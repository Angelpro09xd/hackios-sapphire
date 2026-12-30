// Cascos.dylib, in audiomxd: with Bluetooth headphones there, ringtones go to them as music does (A2DP).
// iOS plays them over the calls' channel (HFP), whose voice this phone's controller does not take from the processor.
#import <Foundation/Foundation.h>
#import <CoreAudio/CoreAudioTypes.h>
#include <objc/runtime.h>
#include <dlfcn.h>
typedef UInt32 Obj; typedef struct { UInt32 sel, scope, el; } Addr;
static OSStatus (*getSize)(Obj, const Addr *, UInt32, const void *, UInt32 *); static OSStatus (*getData)(Obj, const Addr *, UInt32, const void *, UInt32 *, void *);
static BOOL blue(Obj owner, int depth) {        // the Bluetooth device is hidden from the system's list: its plug-in's has it
	Addr a = { 'dev#', 'glob', 0 }; UInt32 n = 0; Obj ids[128]; BOOL found = NO;
	if (!getSize(owner, &a, 0, NULL, &n) && n <= sizeof(ids) && !getData(owner, &a, 0, NULL, &n, ids))
		for (UInt32 i = 0; i < n / 4; i++) { Addr t = { 'tran', 'glob', 0 }; UInt32 v = 0, s = 4; OSStatus e = getData(ids[i], &t, 0, NULL, &s, &v); if (!e && v == 'blue') found = YES; }
	a.sel = 'plg#'; n = 0; if (depth == 0 && !getSize(owner, &a, 0, NULL, &n) && n <= sizeof(ids) && !getData(owner, &a, 0, NULL, &n, ids)) for (UInt32 i = 0; i < n / 4; i++) found |= blue(ids[i], 1);
	return found; }
static BOOL headphones(void) { return getSize && getData && blue(1, 0); }
static id mapped(id v) { static NSSet *tones; static dispatch_once_t o; dispatch_once(&o, ^{ tones = [NSSet setWithArray:@[@"RingtonePreview", @"Ringtone"]]; });
	if (![v isKindOfClass:NSString.class] || ![tones containsObject:v]) return v;
	BOOL b = headphones(); NSLog(@"cascos: %@, headphones %d", v, b); return b ? @"MediaPlayback" : v; }
static id deep(id p) {
	if ([p isKindOfClass:NSDictionary.class]) { id v = p[@"AudioCategory"], m = v ? mapped(v) : nil; if (m == v) return p; NSMutableDictionary *d = [p mutableCopy]; d[@"AudioCategory"] = m; return d; }
	if ([p isKindOfClass:NSArray.class]) { NSMutableArray *a = [NSMutableArray array]; for (id e in p) [a addObject:deep(e)]; return a; }
	return p; }
static void hook(Class c) { unsigned n = 0; Method *l = class_copyMethodList(c, &n);
	for (unsigned i = 0; i < n; i++) { SEL s = method_getName(l[i]); const char *q = sel_getName(s); IMP old = method_getImplementation(l[i]);
		if (!strcmp(q, "setPropertiesInternal:usingErrorHandlingStrategy:outPropertiesErrors:") || !strcmp(q, "setOrderedPropertiesInternal:usingErrorHandlingStrategy:outPropertiesErrors:"))
			method_setImplementation(l[i], imp_implementationWithBlock(^int(id x, id p, unsigned char st, void *e) { return ((int (*)(id, SEL, id, unsigned char, void *))old)(x, s, deep(p), st, e); }));
		else if (!strcmp(q, "setPropertyForKeyInternal:value:fromPropertiesBatch:"))
			method_setImplementation(l[i], imp_implementationWithBlock(^int(id x, id k, id v, id b) { return ((int (*)(id, SEL, id, id, id))old)(x, s, k, [k isEqual:@"AudioCategory"] ? mapped(v) : v, b); }));
		else continue;
		NSLog(@"cascos: %s %s %s", class_getName(c), q, method_getTypeEncoding(l[i])); }
	free(l); }
__attribute__((constructor)) static void go(void) { getSize = dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyDataSize"); getData = dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyData");
	for (int i = 0; i < 2; i++) { Class c = objc_getClass(i ? "MXCoreSession" : "MXSession"); NSLog(@"cascos: class %d %p, hal %p", i, c, getData); if (c) hook(c); } }
