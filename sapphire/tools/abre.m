// abre BUNDLE: opens an app through FrontBoard, as uiopen does; or `abre -l WORD`: what LaunchServices has with that word
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <dlfcn.h>
int main(int c, char **v) { @autoreleasepool {
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 2); dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", 2);
	id w = ((id(*)(id, SEL))objc_msgSend)(objc_getClass("LSApplicationWorkspace"), sel_registerName("defaultWorkspace"));
	if (c > 2 && !strcmp(v[1], "-u")) { BOOL r = ((BOOL(*)(id, SEL, id, id))objc_msgSend)(w, sel_registerName("openSensitiveURL:withOptions:"), [NSURL URLWithString:[NSString stringWithUTF8String:v[2]]], nil); printf("open %s: %d\n", v[2], r); return 0; }
	if (c > 2) { for (id p in ((id(*)(id, SEL))objc_msgSend)(w, sel_registerName("allInstalledApplications"))) { NSString *b = [p valueForKey:@"applicationIdentifier"]; if (strcasestr(b.UTF8String, v[2])) printf("%s type %s tags %s\n", b.UTF8String, [[p valueForKey:@"applicationType"] description].UTF8String, [[p valueForKey:@"appTags"] description].UTF8String); } return 0; }
	BOOL r = ((BOOL(*)(id, SEL, id))objc_msgSend)(w, sel_registerName("openApplicationWithBundleID:"), [NSString stringWithUTF8String:v[1]]); printf("open %s: %d\n", v[1], r);
} return 0; }
