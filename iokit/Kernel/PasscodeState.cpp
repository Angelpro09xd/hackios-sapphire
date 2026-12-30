/*
 * The device passcode without a Secure Enclave: a state machine (none, locked, unlocked; tries counted and backed off as iOS
 * does) and a salted PBKDF2-HMAC-SHA256 verifier of the passcode, never the passcode. It locks the phone's interface; it encrypts
 * nothing: whoever reads the flash reads the data, and can try passcodes against the verifier at their leisure.
 *
 * The state lives here, and on the data volume as a blob userland/init/codigo.c keeps (kern.darwin.passcode_bag, root alone reads
 * or writes it): put back before launchd starts, written again after each change (kern.darwin.passcode_wait). No blob: no passcode.
 * Boot-arg nopass=1 leaves the blob unread: the way back in when the passcode is forgotten.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <mach/mach_time.h>
#include <kern/clock.h>
#include <kern/startup.h>
extern "C" {
#include <corecrypto/cc.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccsha2.h>
}

#include "PasscodeState.h"

#define PASS_MAX        256
#define ITERATIONS      20000
#define FAILED_SHOWN    9               /* (at 10 SpringBoard disables the phone for good) */
#define MSG_LOCK_STATE  0xe3ffd00du     /* what Apple's driver tells its clients (MobileKeyBag, UserEventAgent) */
#define MSG_FIRST       0xe3ffd00fu

static TUNABLE(uint32_t, gNoPass, "nopass", 0);

struct Bag {
	char     magic[8];
	uint32_t version, flags, iterations, failed;    /* flags: 1, a passcode is set */
	uint8_t  salt[16], verifier[32];
	uint8_t  check[32];                             /* against a torn file; no secret */
};
static_assert(sizeof(Bag) == 104, "the blob on the data volume");

static const char kMagic[8] = "DWNPASS";
static const uint8_t kCheckKey[] = "Darwin passcode state v1";

static IOLock *    gLock;               /* what follows; held across nothing that blocks */
static IOService * gService;
static struct {
	bool     set, locked, since;    /* SINCE: unlocked since boot */
	uint32_t failed;
	uint32_t secret;                /* grows as the verifier changes */
	uint32_t saved;                 /* grows with whatever the blob holds */
	uint64_t until;                 /* continuous time no try is taken before */
	uint32_t iterations;
	uint8_t  salt[16], verifier[32];
} gPass = { .since = true };

static volatile uint32_t gGood;         /* right passcodes so far */
extern "C" uint32_t darwin_passcode_unlocks(void);
uint32_t
darwin_passcode_unlocks(void)
{
	return gGood;
}

#define TELL_STATE      1u
#define TELL_FIRST      2u

static void
tell(uint32_t what)
{
	if (what != 0 && gService != NULL) {
		if (what & TELL_FIRST) {
			gService->messageClients(MSG_FIRST);
		}
		gService->messageClients(MSG_LOCK_STATE);
	}
}

static void
changed(void)                           /* gLock held: the blob is another now */
{
	gPass.saved++;
	IOLockWakeup(gLock, &gPass.saved, false);
}

static void
backOff(void)                           /* gLock held */
{
	static const uint16_t minutes[] = { 1, 5, 15, 15 };
	uint64_t wait = 0;

	if (gPass.failed >= 5) {
		const uint32_t n = gPass.failed - 5;

		nanoseconds_to_absolutetime((uint64_t) (n < 4 ? minutes[n] : 60) * 60 * NSEC_PER_SEC, &wait);
		wait += mach_continuous_time();
	}
	gPass.until = wait;
}

static uint64_t
backOffLeft(void)                       /* gLock held; seconds */
{
	const uint64_t now = mach_continuous_time();
	uint64_t ns;

	if (gPass.until <= now) {
		return 0;
	}
	absolutetime_to_nanoseconds(gPass.until - now, &ns);
	return (ns + NSEC_PER_SEC - 1) / NSEC_PER_SEC;
}

static void
derive(const uint8_t * pass, size_t length, const uint8_t salt[16], uint32_t iterations, uint8_t out[32])
{
	const struct ccdigest_info * di = ccsha256_di();
	uint64_t keyed[64], work[64];
	const uint8_t one[4] = { 0, 0, 0, 1 };
	uint8_t u[32];

	if (cchmac_di_size(di) > sizeof(keyed)) {
		panic("PasscodeState: an HMAC context of %lu bytes", (unsigned long) cchmac_di_size(di));
	}
	cchmac_init(di, (cchmac_ctx_t) keyed, length, pass);
	memcpy(work, keyed, sizeof(work));
	cchmac_update(di, (cchmac_ctx_t) work, 16, salt);
	cchmac_update(di, (cchmac_ctx_t) work, sizeof(one), one);
	cchmac_final(di, (cchmac_ctx_t) work, u);
	memcpy(out, u, sizeof(u));
	for (uint32_t i = 1; i < iterations; i++) {
		memcpy(work, keyed, sizeof(work));
		cchmac_update(di, (cchmac_ctx_t) work, sizeof(u), u);
		cchmac_final(di, (cchmac_ctx_t) work, u);
		for (unsigned j = 0; j < sizeof(u); j++) {
			out[j] ^= u[j];
		}
	}
	cc_clear(sizeof(keyed), keyed);
	cc_clear(sizeof(work), work);
	cc_clear(sizeof(u), u);
}

static void
unlocked(uint32_t * what)               /* gLock held */
{
	if (!gPass.since) {
		gPass.since = true;
		*what |= TELL_FIRST;
	}
	if (gPass.locked) {
		gPass.locked = false;
		*what |= TELL_STATE;
	}
}

/* A try: right, wrong (counted), or not taken. The derivation runs unlocked, on a copy. */
static IOReturn
tryPass(const uint8_t * pass, size_t length, bool unlock)
{
	uint8_t salt[16], key[32];
	uint32_t iterations, secret, what = 0, failed = 0;
	bool good;

	IOLockLock(gLock);
	if (!gPass.set) {
		IOLockUnlock(gLock);
		return kIOReturnSuccess;
	}
	/* (MobileKeyBag's words: this one is "blocked", the one at the end "wrong", and only after that Settings asks again) */
	if (backOffLeft() != 0) {
		IOLockUnlock(gLock);
		return kIOReturnNotReady;
	}
	if (length == 0) {        /* (none given is not a try) */
		IOLockUnlock(gLock);
		return kIOReturnNotPermitted;
	}
	memcpy(salt, gPass.salt, sizeof(salt));
	iterations = gPass.iterations;
	secret = gPass.secret;
	IOLockUnlock(gLock);

	derive(pass, length, salt, iterations, key);

	IOLockLock(gLock);
	good = secret == gPass.secret && cc_cmp_safe(sizeof(key), key, gPass.verifier) == 0;
	if (good) {
		gGood++;
		if (gPass.failed != 0) {
			gPass.failed = 0;
			changed();
		}
		gPass.until = 0;
		if (unlock) {
			unlocked(&what);
		}
	} else if (secret == gPass.secret) {
		failed = ++gPass.failed;
		backOff();
		changed();
		what |= TELL_STATE;
	}
	IOLockUnlock(gLock);
	cc_clear(sizeof(key), key);
	if (failed != 0) {
		IOLog("PasscodeState: a wrong passcode, %u in a row\n", failed);
	}
	tell(what);
	return good ? kIOReturnSuccess : kIOReturnNotReadable;
}

static IOReturn
fetch(uint64_t at, uint64_t length, uint8_t * into, size_t * got)
{
	*got = 0;
	if (length == 0) {
		return kIOReturnSuccess;
	}
	if (length > PASS_MAX || at == 0 || copyin((user_addr_t) at, into, (size_t) length) != 0) {
		return kIOReturnBadArgument;
	}
	*got = (size_t) length;
	return kIOReturnSuccess;
}

/*
 * A passcode may come as the name of the context that holds it (16 bytes, MiniCredentialManager.cpp): the passcode put in its
 * place, and the name into CONTEXT. (A passcode of 16 characters that is also a living context's random name does not happen.)
 */
static bool
fromContext(uint8_t pass[PASS_MAX], size_t * length, uint8_t context[16])
{
	uint8_t inside[PASS_MAX];
	size_t n = 0;
	bool found = false;

	if (*length == 16 && credentialPassphrase(pass, inside, sizeof(inside), &n)) {
		memcpy(context, pass, 16);
		cc_clear(PASS_MAX, pass);
		memcpy(pass, inside, n);
		*length = n;
		found = true;
	}
	cc_clear(sizeof(inside), inside);
	return found;
}

/* aks_unlock_device: { bag, the passcode's address, its length } */
IOReturn
passcodeUnlock(IOExternalMethodArguments * args)
{
	uint8_t pass[PASS_MAX];
	size_t length = 0;
	IOReturn ret = kIOReturnSuccess;

	if (args->scalarInputCount >= 3) {
		ret = fetch(args->scalarInput[1], args->scalarInput[2], pass, &length);
	}
	if (ret == kIOReturnSuccess) {
		uint8_t context[16];
		const bool named = fromContext(pass, &length, context);

		ret = length != 0 ? tryPass(pass, length, true) : passcodeLocked() ? kIOReturnNotPermitted : kIOReturnSuccess;
		if (named && length != 0 && ret == kIOReturnSuccess) {
			credentialValidated(context);
		}
	}
	cc_clear(sizeof(pass), pass);
	return ret;
}

/* a reference names the context the passcode is in and, after it, the one to say in that it was right: every one it names */
static void
validatedAll(const uint8_t * item, size_t length)
{
	for (size_t at = 0; length <= 128 && at + 16 <= length; at++) {
		credentialValidated(item + at);
	}
}

IOReturn
passcodeVerify(const uint8_t * item, size_t length)
{
	uint8_t pass[PASS_MAX], context[16];
	uint32_t n, size;
	size_t passLength;
	bool named;
	IOReturn ret;

	/* (Settings gives the context's name inside a longer reference: found by itself, 128 random bits are no other's) */
	for (size_t at = 0; length > 16 && length <= 64 && at + 16 <= length; at++) {
		memcpy(pass, item + at, 16);
		passLength = 16;
		if (fromContext(pass, &passLength, context)) {
			if (passLength == 0) {
				continue;       /* (only to be told: the passcode is before it, bare) */
			}
			ret = tryPass(pass, passLength, false);
			if (ret == kIOReturnSuccess) {
				validatedAll(item, length);
			}
			cc_clear(sizeof(pass), pass);
			return ret;
		}
	}
	if (length < 8) {
		return kIOReturnBadArgument;
	}
	memcpy(&n, item, 4);
	memcpy(&size, item + 4, 4);
	if (n < 1 || size > length - 8 || size > PASS_MAX) {
		return kIOReturnBadArgument;
	}
	memcpy(pass, item + 8, size);
	passLength = size;
	named = fromContext(pass, &passLength, context);
	ret = tryPass(pass, passLength, false);
	if (passLength != 0 && ret == kIOReturnSuccess) {
		if (named) {
			credentialValidated(context);
		}
		validatedAll(item + 8 + size, length - 8 - size);
	}
	cc_clear(sizeof(pass), pass);
	return ret;
}

/* aks_change_secret: { bag, flags, 0xff, old, its length, new, its length, ... }; an empty new one: no passcode any more */
IOReturn
passcodeChange(IOExternalMethodArguments * args)
{
	uint8_t was[PASS_MAX], now[PASS_MAX], salt[16] = {}, key[32] = {};
	size_t wasLength = 0, nowLength = 0;
	bool had;
	IOReturn ret;

	if (args->scalarInputCount < 7) {
		return kIOReturnBadArgument;
	}
	ret = fetch(args->scalarInput[3], args->scalarInput[4], was, &wasLength);
	if (ret == kIOReturnSuccess) {
		ret = fetch(args->scalarInput[5], args->scalarInput[6], now, &nowLength);
	}
	if (ret == kIOReturnSuccess) {
		uint8_t context[16];

		(void) fromContext(was, &wasLength, context);
		(void) fromContext(now, &nowLength, context);
	}
	IOLockLock(gLock);
	had = gPass.set;
	IOLockUnlock(gLock);
	if (ret == kIOReturnSuccess && had) {
		ret = tryPass(was, wasLength, false);
	}
	if (ret == kIOReturnSuccess) {
		uint32_t what = TELL_STATE;

		if (nowLength != 0) {
			read_random(salt, sizeof(salt));
			derive(now, nowLength, salt, ITERATIONS, key);
		}
		IOLockLock(gLock);
		gPass.set = nowLength != 0;
		gPass.iterations = ITERATIONS;
		memcpy(gPass.salt, salt, sizeof(salt));
		memcpy(gPass.verifier, key, sizeof(key));
		gPass.failed = 0;
		gPass.until = 0;
		gPass.secret++;
		unlocked(&what);
		changed();
		IOLockUnlock(gLock);
		IOLog("PasscodeState: the passcode is %s\n", nowLength == 0 ? "taken away" : had ? "another" : "set");
		tell(what);
	}
	cc_clear(sizeof(was), was);
	cc_clear(sizeof(now), now);
	cc_clear(sizeof(key), key);
	return ret;
}

void
passcodeLock(void)
{
	uint32_t what = 0;

	IOLockLock(gLock);
	if (gPass.set && !gPass.locked) {
		gPass.locked = true;
		what = TELL_STATE;
	}
	IOLockUnlock(gLock);
	tell(what);
}

bool
passcodeLocked(void)
{
	bool locked;

	IOLockLock(gLock);
	locked = gPass.set && gPass.locked;
	IOLockUnlock(gLock);
	return locked;
}

void
passcodeView(PasscodeView * view)
{
	IOLockLock(gLock);
	view->bits = (gPass.set ? 0 : 2u) | (gPass.set && gPass.locked ? 1u : 0) | (gPass.since ? 4u : 0);
	view->lockState = !gPass.set ? 3 : gPass.locked ? 1 : 0;
	view->failed = gPass.set ? MIN(gPass.failed, (uint32_t) FAILED_SHOWN) : 0;
	view->backoff = gPass.set ? backOffLeft() : 0;
	IOLockUnlock(gLock);
}

extern "C" int
darwin_passcode_biometric(const char * who)
{
	uint32_t what = 0;
	int error = 0;

	IOLockLock(gLock);
	if (!gPass.set || !gPass.since || gPass.failed >= 5) {
		error = EPERM;                  /* the passcode itself is wanted */
	} else {
		gPass.until = 0;
		unlocked(&what);
	}
	IOLockUnlock(gLock);
	if (error == 0 && what != 0) {
		IOLog("PasscodeState: unlocked by %s\n", who);
	}
	tell(what);
	return error;
}

static void
seal(const Bag * bag, uint8_t check[32])
{
	cchmac(ccsha256_di(), sizeof(kCheckKey), kCheckKey, offsetof(Bag, check), bag, check);
}

extern "C" int darwin_passcode_bag(void * bytes, size_t length, bool put);
extern "C" int darwin_passcode_wait(uint32_t * seen);

/* The blob out (PUT false), or in: once, before the interface starts. */
int
darwin_passcode_bag(void * bytes, size_t length, bool put)
{
	static bool loaded;
	Bag * bag = (Bag *) bytes;
	uint8_t check[32];
	uint32_t what = TELL_STATE;

	if (length != sizeof(Bag) || gLock == NULL) {
		return EINVAL;
	}
	if (!put) {
		bzero(bag, sizeof(*bag));
		memcpy(bag->magic, kMagic, sizeof(kMagic));
		bag->version = 1;
		IOLockLock(gLock);
		if (gPass.set) {
			bag->flags = 1;
			bag->iterations = gPass.iterations;
			bag->failed = gPass.failed;
			memcpy(bag->salt, gPass.salt, sizeof(bag->salt));
			memcpy(bag->verifier, gPass.verifier, sizeof(bag->verifier));
		}
		IOLockUnlock(gLock);
		seal(bag, bag->check);
		return 0;
	}
	seal(bag, check);
	if (memcmp(bag->magic, kMagic, sizeof(kMagic)) != 0 || bag->version != 1 || cc_cmp_safe(sizeof(check), check, bag->check) != 0) {
		return EBADMSG;
	}
	if (bag->flags != 0 && (bag->iterations < 1000 || bag->iterations > 1000000)) {
		return EBADMSG;
	}
	if (gNoPass) {
		IOLog("PasscodeState: nopass=1: the passcode is not asked for\n");
		return 0;
	}
	IOLockLock(gLock);
	if (loaded || gPass.set) {
		IOLockUnlock(gLock);
		return EBUSY;
	}
	loaded = true;
	if (bag->flags & 1) {
		gPass.set = gPass.locked = true;
		gPass.since = false;
		gPass.iterations = bag->iterations;
		gPass.failed = bag->failed;
		memcpy(gPass.salt, bag->salt, sizeof(bag->salt));
		memcpy(gPass.verifier, bag->verifier, sizeof(bag->verifier));
		gPass.secret++;
		backOff();
	}
	IOLockUnlock(gLock);
	IOLog("PasscodeState: from the data volume: %s\n", bag->flags & 1 ? "a passcode, locked" : "no passcode");
	tell(what);
	return 0;
}

/* Until the blob is another than SEEN counts (the count it is at now is given back), or a signal comes. */
int
darwin_passcode_wait(uint32_t * seen)
{
	int error = 0;

	IOLockLock(gLock);
	while (gPass.saved == *seen && error == 0) {
		if (IOLockSleep(gLock, &gPass.saved, THREAD_ABORTSAFE) != THREAD_AWAKENED) {
			error = EINTR;
		}
	}
	*seen = gPass.saved;
	IOLockUnlock(gLock);
	return error;
}

void
passcodeStart(IOService * service)
{
	if (gLock == NULL) {
		gLock = IOLockAlloc();
	}
	gService = service;
}
