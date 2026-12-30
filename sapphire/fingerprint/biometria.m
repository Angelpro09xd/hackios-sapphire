/*
 * biometria: iOS's Touch ID service (com.apple.biometrickitd) for the fingerprint sensor in the display.
 *
 * Apple's own daemon asks the Secure Enclave for everything; this one is a subclass, made at run time, of the
 * same server class (BiometricSupport's BiometricKitXPCServer: the protocol, the entitlements it asks of every
 * program, the queue of operations) whose commands go to fpd instead (/var/run/fpd.sock, see fpd.c). Settings,
 * LocalAuthentication and SpringBoard talk to it as on any iPhone with Touch ID.
 *
 * What a match is worth is not decided here: fpd's op 26 leaves it in the kernel, and kern.sweet_qsee_acm says it
 * in the asking program's credential context only if the sensor's driver really made one in the last 3 s.
 * The lock screen stays fpd's (it unlocks by itself); an operation "for unlock" only waits here.
 *
 * Fingers: fpd's slots are the truth; their UUIDs and dates are in /var/root/fp/identities.plist.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_FINGERS 5
#define PLIST @"/var/root/fp/identities.plist"
#define PREFS @"/var/mobile/Library/Preferences/com.sapphire.fingerprint.plist"
enum { kFingerDown = 63, kFingerUp = 64, kEnrollPercent = 100, kEnrollFailed = 0x43, kStatusCancelled = 0x50 };
enum { kEnrollOperation = 1, kMatchOperation = 2 };
enum { kOperationCancelled = 4 };
#define LOCKED_OUT (1u << 8)             /* of the lock state's bits: too many failures, the passcode is asked for */

#define SEND(type, ...) ((type(*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define GET(o, sel) SEND(id)((o), @selector(sel))
#define GETI(o, sel) SEND(int)((o), @selector(sel))

@interface NSObject (biometrics)
- (id)runningBioOp; - (id)client; - (id)acmContext; - (id)uuid; - (id)identities;
- (void)addIdentityObject:(id)i; - (void)updateEnrollmentChangedNotification:(BOOL)b;
- (void)sendStatusMessage:(unsigned)m toClient:(id)c; - (void)switchToNextBioOperation:(BOOL)b;
- (void)matchResult:(id)i details:(id)d; - (void)enrollResult:(id)i details:(id)d;
- (void)setUserID:(unsigned)u; - (void)setUuid:(id)u; - (void)setCreationTime:(id)d; - (void)setType:(int)t; - (void)setName:(id)n;
- (void)setUnlockEnabled:(int)v; - (void)setIdentificationEnabled:(int)v; - (void)setLoginEnabled:(int)v; - (void)setApplePayEnabled:(int)v;
- (void)setBiometryEnabled:(int)v;
- (unsigned)cancelledMessage; - (BOOL)forUnlock; - (BOOL)forPreArm; - (BOOL)stopOnSuccess; - (int)unlockEnabled;
@end

struct identity_key { unsigned user; unsigned char uuid[16]; } __attribute__((packed));

static id server;
static dispatch_queue_t events;         /* fpd's lines and what follows from them, in order */
static int sock = -1;
static BOOL lockedOut;
static int enrollFirst;

static void
say(const char *format, ...)
{
	char line[400]; va_list ap;
	va_start(ap, format); vsnprintf(line, sizeof line, format, ap); va_end(ap);
	os_log(OS_LOG_DEFAULT, "biometria: %{public}s", line);
	time_t now = time(NULL); struct tm t; localtime_r(&now, &t);
	printf("%02d:%02d:%02d %s\n", t.tm_hour, t.tm_min, t.tm_sec, line); fflush(stdout);
}

/* ---- fpd ---- */

static int
fpdOpen(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/var/run/fpd.sock" };
	int s = socket(AF_UNIX, SOCK_STREAM, 0), one = 1;

	setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
		close(s);
		return -1;
	}
	return s;
}

/* one command, on a connection of its own; its lines up to END, OK or ERR */
static NSArray *
fpdAsk(NSString *command)
{
	NSMutableArray *lines = [NSMutableArray array];
	int s = fpdOpen();
	if (s < 0) {
		return lines;
	}
	struct timeval wait = { 8, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
	const char *text = [command stringByAppendingString:@"\n"].UTF8String;
	write(s, text, strlen(text));
	FILE *f = fdopen(s, "r");
	char line[512];
	while (f != NULL && fgets(line, sizeof line, f) != NULL) {
		line[strcspn(line, "\r\n")] = 0;
		NSString *l = [NSString stringWithUTF8String:line] ?: @"";
		if ([l isEqual:@"END"]) {
			break;
		}
		[lines addObject:l];
		if ([l hasPrefix:@"OK"] || [l hasPrefix:@"ERR"]) {
			break;
		}
	}
	f != NULL ? fclose(f) : close(s);
	return lines;
}

static void fpdLine(NSString *line);

/* the lasting connection: requests and enrolments. Its lines are handled on `events` */
static BOOL
fpdSay(NSString *command)
{
	if (sock < 0) {
		int s = sock = fpdOpen();
		if (s < 0) {
			say("fpd does not answer: %s", strerror(errno));
			return NO;
		}
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
			FILE *f = fdopen(dup(s), "r");
			char line[512];
			while (f != NULL && fgets(line, sizeof line, f) != NULL) {
				line[strcspn(line, "\r\n")] = 0;
				NSString *l = [NSString stringWithUTF8String:line] ?: @"";
				dispatch_async(events, ^{ fpdLine(l); });
			}
			if (f != NULL) {
				fclose(f);
			}
			dispatch_async(events, ^{
				say("fpd went away");
				close(s);
				if (sock == s) {
					sock = -1;
				}
			});
		});
	}
	const char *text = [command stringByAppendingString:@"\n"].UTF8String;
	return write(sock, text, strlen(text)) > 0;
}

/* ---- the fingers ---- */

static NSMutableDictionary *
known(void)
{
	return [NSMutableDictionary dictionaryWithContentsOfFile:PLIST] ?: [NSMutableDictionary dictionary];
}

static NSString *
slotOf(NSUUID *uuid)
{
	NSDictionary *k = known();
	for (NSString *slot in k) {
		if ([k[slot][@"uuid"] isEqual:uuid.UUIDString]) {
			return slot;
		}
	}
	return nil;
}

static id
identityOfSlot(int slot)
{
	NSUUID *want = [[NSUUID alloc] initWithUUIDString:known()[@(slot).stringValue][@"uuid"] ?: @""];
	for (id i in [server identities]) {
		if (want != nil && [[i uuid] isEqual:want]) {
			return i;
		}
	}
	return nil;
}

/* a finger in fpd's SLOT, as the server keeps them; its UUID is made the first time it is seen */
static id
identityMake(int slot, NSString *name)
{
	NSMutableDictionary *k = known(), *entry = [k[@(slot).stringValue] mutableCopy];
	if (entry == nil) {
		entry = [@{ @"uuid": NSUUID.UUID.UUIDString, @"created": NSDate.date } mutableCopy];
		k[@(slot).stringValue] = entry;
		[k writeToFile:PLIST atomically:YES];
	}
	id i = [[objc_getClass("BiometricKitIdentity") alloc] init];
	[i setUserID:501];
	[i setType:1];
	[i setUuid:[[NSUUID alloc] initWithUUIDString:entry[@"uuid"]]];
	[i setName:name];
	[i setCreationTime:entry[@"created"]];
	return i;
}

static NSString *
nameIn(NSString *line)                    /* FINGER slot fid size name */
{
	NSArray *w = [line componentsSeparatedByString:@" "];
	return w.count > 4 ? [[w subarrayWithRange:NSMakeRange(4, w.count - 4)] componentsJoinedByString:@" "] : @"";
}

static void
loadFingers(void)
{
	NSMutableDictionary *k = known();
	NSMutableSet *gone = [NSMutableSet setWithArray:k.allKeys];
	for (NSString *l in fpdAsk(@"LIST")) {
		if (![l hasPrefix:@"FINGER "]) {
			continue;
		}
		int slot = [[l componentsSeparatedByString:@" "][1] intValue];
		[gone removeObject:@(slot).stringValue];
		if (identityOfSlot(slot) == nil) {
			[server addIdentityObject:identityMake(slot, nameIn(l))];
		}
	}
	if (gone.count != 0) {
		k = known();
		[k removeObjectsForKeys:gone.allObjects];
		[k writeToFile:PLIST atomically:YES];
	}
	say("%lu fingers", (unsigned long)[[server identities] count]);
}

/* ---- what fpd says ---- */

static NSDictionary *
details(BOOL credential)
{
	return @{ @"BKMatchDetailLockoutState": @(lockedOut ? LOCKED_OUT : 0), @"BKMatchDetailUnlocked": @NO,
		@"BKMatchDetailCredentialAdded": @(credential), @"BKMatchDetailResultIgnored": @NO };
}

static void
fpdLine(NSString *line)
{
	NSArray *w = [line componentsSeparatedByString:@" "];
	NSString *what = w[0];
	NSObject *lock = object_getIvar(server, class_getInstanceVariable([server class], "_bioOpsQueue"));

	@synchronized(lock) {
		id op = [server runningBioOp], client = [op client];
		const int type = op != nil ? GETI(op, type) : 0;

		if (![what isEqual:@"OK"] && ![what isEqual:@"CANCELLED"]) {
			say("fpd: %s (operation %d)", line.UTF8String, type);
		}
		if (op == nil || GETI(op, status) == kOperationCancelled) {
			return;
		}
		if (type == kMatchOperation) {
			if ([what isEqual:@"DOWN"]) {
				[server sendStatusMessage:kFingerDown toClient:client];
			} else if ([what isEqual:@"UP"]) {
				[server sendStatusMessage:kFingerUp toClient:client];
			} else if ([what isEqual:@"MATCHED"] && w.count >= 3) {
				NSData *acm = [op acmContext];
				BOOL credential = NO;
				lockedOut = NO;
				if (acm.length >= 16) {
					credential = sysctlbyname("kern.sweet_qsee_acm", NULL, NULL, (void *)acm.bytes, 16) == 0;
					say("the match said to the program's context (%lu bytes): %s", (unsigned long)acm.length,
					    credential ? "yes" : strerror(errno));
				}
				id who = identityOfSlot([w[2] intValue]);
				[client matchResult:who details:details(credential)];
				if (who != nil && [op stopOnSuccess]) {
					fpdSay(@"MATCH_CANCEL");
					[server switchToNextBioOperation:NO];
				}
			} else if ([what isEqual:@"NOMATCH"] || [what isEqual:@"LOCKED"]) {
				lockedOut = [what isEqual:@"LOCKED"];
				[client matchResult:nil details:details(NO)];
				if (lockedOut) {
					notify_post("com.apple.BiometricKit.lockoutStateChanged");
				}
			} else if ([what isEqual:@"ERR"]) {
				[server sendStatusMessage:kStatusCancelled toClient:client];
				[server switchToNextBioOperation:NO];
			}
		} else if (type == kEnrollOperation) {
			if ([what isEqual:@"PRESS"]) {
				[server sendStatusMessage:kFingerDown toClient:client];
			} else if ([what isEqual:@"PROGRESS"] && w.count >= 4) {
				const int left = [w[1] intValue], first = [w[3] intValue];
				if (first > 0) {
					enrollFirst = first;
				}
				if (left >= 0 && enrollFirst > 0) {
					[server sendStatusMessage:kEnrollPercent + 100 * (enrollFirst - left) / enrollFirst toClient:client];
				}
				[server sendStatusMessage:kFingerUp toClient:client];
			} else if ([what isEqual:@"DONE"] && w.count >= 2) {
				const int slot = [w[1] intValue];
				NSMutableDictionary *k = known();
				[k removeObjectForKey:@(slot).stringValue];
				[k writeToFile:PLIST atomically:YES];
				id who = identityMake(slot, @"");
				[server addIdentityObject:who];
				[client enrollResult:who details:nil];
				[server switchToNextBioOperation:NO];
				[server updateEnrollmentChangedNotification:YES];
			} else if ([what isEqual:@"FAILED"] || [what isEqual:@"ERR"]) {
				[server sendStatusMessage:kEnrollFailed toClient:client];
				[server switchToNextBioOperation:NO];
			}
		}
	}
}

/* ---- the commands ---- */

@interface Commands : NSObject
@end

@implementation Commands
- (int)performMatchCommand:(id)op
{
	say("a match is asked for: unlock %d, pre-arm %d, stop on success %d, context %lu bytes", [op forUnlock], [op forPreArm],
	    [op stopOnSuccess], (unsigned long)[[op acmContext] length]);
	if (![op forUnlock] && ![op forPreArm]) {
		dispatch_async(events, ^{ fpdSay(@"MATCH"); });
	}
	return 0;
}
- (int)performEnrollCommand:(id)op
{
	say("an enrolment is asked for");
	enrollFirst = 0;
	dispatch_async(events, ^{ fpdSay(@"ENROLL_BEGIN"); });
	return 0;
}
- (int)performPresenceDetectCommand:(id)op
{
	return 0;
}
/* the server marks the operation (cancelled, or paused by another) and calls this; the end of it is told afterwards, as the sensor would */
- (int)performCancelCommand
{
	id op = [server runningBioOp];
	if (op == nil) {
		return 0;
	}
	dispatch_async(events, ^{
		NSObject *lock = object_getIvar(server, class_getInstanceVariable([server class], "_bioOpsQueue"));
		fpdSay(GETI(op, type) == kEnrollOperation ? @"ENROLL_CANCEL" : @"MATCH_CANCEL");
		@synchronized(lock) {
			if ([server runningBioOp] != op) {
				return;
			}
			if (GETI(op, status) == kOperationCancelled) {
				[server sendStatusMessage:[op cancelledMessage] toClient:[op client]];
			}
			[server switchToNextBioOperation:NO];
		}
	});
	return 0;
}
- (int)performRequestMaxIdentityCountCommand:(unsigned *)n
{
	*n = MAX_FINGERS;
	return 0;
}
- (int)performGetFreeIdentityCountCommand:(unsigned)user outCount:(unsigned *)n
{
	*n = MAX_FINGERS - (unsigned)MIN([[server identities] count], MAX_FINGERS);
	return 0;
}
- (int)performRemoveIdentityCommand:(struct identity_key *)key
{
	NSUUID *uuid = [[NSUUID alloc] initWithUUIDBytes:key->uuid];
	NSString *slot = slotOf(uuid);
	NSString *answer = slot != nil ? fpdAsk([@"DELETE " stringByAppendingString:slot]).lastObject : @"ERR unknown finger";
	say("finger in slot %s deleted: %s", slot.UTF8String ?: "?", answer.UTF8String ?: "no answer");
	if (![answer hasPrefix:@"OK"]) {
		return EIO;
	}
	NSMutableDictionary *k = known();
	[k removeObjectForKey:slot];
	[k writeToFile:PLIST atomically:YES];
	return 0;
}
- (int)performRemoveUserDataCommand:(unsigned)user
{
	return [fpdAsk(@"DELETE_ALL").lastObject hasPrefix:@"OK"] ? 0 : EIO;
}
- (int)performGetSKSLockStateCommand:(unsigned)user outState:(unsigned *)state
{
	if ([server runningBioOp] == nil) {      /* (with one running fpd may be busy with a press, and says a lockout by itself) */
		NSString *status = fpdAsk(@"STATUS").lastObject ?: @"";
		lockedOut = [status containsString:@"lockedout=1"];
	}
	*state = lockedOut ? LOCKED_OUT : 0;
	NSDictionary *trial = [NSDictionary dictionaryWithContentsOfFile:@"/var/root/fp/lockstate.plist"];   /* to learn the bits */
	if (trial != nil) {
		*state = [trial[@"bits"] unsignedIntValue];
	}
	return 0;
}
- (int)performGetSystemProtectedConfigCommand:(id __autoreleasing *)out
{
	id c = [[objc_getClass("SystemProtectedConfig") alloc] init];
	[c setBiometryEnabled:1]; [c setUnlockEnabled:1]; [c setIdentificationEnabled:1]; [c setLoginEnabled:1];
	*out = c;
	return 0;
}
- (int)performGetProtectedConfigCommand:(unsigned)user outSetCfg:(id __autoreleasing *)set outEffectiveCfg:(id __autoreleasing *)effective
{
	NSNumber *unlock = [NSDictionary dictionaryWithContentsOfFile:PREFS][@"unlockEnabled"];
	for (int i = 0; i < 2; i++) {
		id c = [[objc_getClass("UserProtectedConfig") alloc] init];
		[c setUnlockEnabled:unlock == nil || unlock.boolValue]; [c setIdentificationEnabled:1]; [c setLoginEnabled:1]; [c setApplePayEnabled:0];
		id __autoreleasing *out = i == 0 ? set : effective;
		if (out != NULL) {
			*out = c;
		}
	}
	return 0;
}
- (int)performSetProtectedConfigCommand:(unsigned)user cfg:(id)c authData:(void *)auth
{
	const int unlock = [c unlockEnabled];
	if (unlock == 0 || unlock == 1) {
		NSMutableDictionary *p = [NSMutableDictionary dictionaryWithContentsOfFile:PREFS] ?: [NSMutableDictionary dictionary];
		p[@"unlockEnabled"] = @(unlock == 1);
		[p writeToFile:PREFS atomically:YES];
		(void)fpdAsk(@"PREFS");
		notify_post("com.sapphire.fp.prefs");
	}
	say("setting: unlock with the finger %d", unlock);
	return 0;
}
- (BOOL)validateAllUsers { return YES; }
- (BOOL)isFingerprintModificationRestricted { return NO; }
- (int)isValidUser:(unsigned)user { return 0; }
/* the names: the rest of what the server keeps of a finger is fpd's */
- (int)saveCatacombForIdentity:(id)identity
{
	NSString *slot = slotOf([identity uuid]), *name = GET(identity, name) ?: @"";
	if (slot != nil && name.length != 0) {
		(void)fpdAsk([NSString stringWithFormat:@"RENAME %@ %@", slot, [name stringByReplacingOccurrencesOfString:@"\n" withString:@" "]]);
	}
	return 0;
}
/* the server's file of the Secure Enclave's templates (the "catacomb"): there is none */
- (int)loadCatacomb { return 0; }
- (int)loadCatacombAfterFirstUnlock { return 0; }
- (int)loadCatacombForUser:(unsigned)user { return 0; }
- (int)checkCatacombForUser:(unsigned)user { return 0; }
- (int)saveCatacomb { return 0; }
- (int)saveCatacombForComponents:(id)components { return 0; }
- (int)saveCatacombIfDirtyWithInterval:(double)interval andDelay:(double)delay { return 0; }
- (int)readCatacombState { return 0; }
- (int)cacheCatacombInfo { return 0; }
- (int)handleCatacombUnlock { return 0; }
- (void)deleteUnusedCatacombFiles { }
- (void)validateUsersKeybagUUIDs { }
@end

int
main(void)
{
	@autoreleasepool {
		say("starting");
		events = dispatch_queue_create("dev.darwin.biometria", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
		dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit", RTLD_NOW);
		dlopen("/System/Library/PrivateFrameworks/BiometricSupport.framework/BiometricSupport", RTLD_NOW);
		Class base = objc_getClass("BiometricKitXPCServer");
		if (base == Nil) {
			say("no BiometricKitXPCServer: idle");
			pause();
		}
		Class own = objc_allocateClassPair(base, "BiometricKitXPCServerFOD", 0);
		unsigned n = 0;
		Method *m = class_copyMethodList(Commands.class, &n);
		for (unsigned i = 0; i < n; i++) {
			SEL s = method_getName(m[i]);
			if (class_getInstanceMethod(base, s) == NULL) {
				say("the server has no %s", sel_getName(s));
			}
			class_addMethod(own, s, method_getImplementation(m[i]), method_getTypeEncoding(m[i]));
		}
		free(m);
		objc_registerClassPair(own);
		server = [[own alloc] init];
		if (server == nil) {
			say("the server does not start");
			sleep(10);
			return 1;
		}
		(void)GETI(server, serviceConnect);
		for (int i = 0; i < 60 && ![fpdAsk(@"STATUS").lastObject hasPrefix:@"OK"]; i++) {
			sleep(1);
		}
		loadFingers();
		NSXPCListener *listener = SEND(id, NSString *)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"), @"com.apple.biometrickitd");
		listener.delegate = server;
		[listener resume];
		notify_post("com.apple.BiometricKit.serverStarted");
		say("listening");
		/* a finger enrolled or deleted in the Huella app shows in Settings too */
		int token;
		notify_register_dispatch("com.sapphire.fp.fingers", &token, events, ^(int t) { loadFingers(); });
		/* the pages' drawings without a finger: root's lines, as if fpd said them (only of progress: never a match or an end) */
		notify_register_dispatch("dev.darwin.biometria.drawing", &token, events, ^(int t) {
			NSString *text = [NSString stringWithContentsOfFile:@"/var/root/fp/drawing.txt" encoding:NSUTF8StringEncoding error:NULL];
			for (NSString *l in [text componentsSeparatedByString:@"\n"]) {
				if ([l hasPrefix:@"PRESS"] || [l hasPrefix:@"PROGRESS "] || [l isEqual:@"DOWN"] || [l isEqual:@"UP"]) {
					fpdLine(l);
				}
			}
		});
		[NSRunLoop.mainRunLoop run];
	}
	return 0;
}
