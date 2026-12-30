// Ajustes.dylib: the tweaks' settings in the Settings application of iOS 27. Its first list is SwiftUI, with no
// PSUIPrefsListController for PreferenceLoader to add rows to, so a "Tweaks" button on its bar opens a list of the same files
// (/var/jb/Library/PreferenceLoader/Preferences), each opening its own panel (a PreferenceBundle, or a plist of items).
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#define JB @"/var/jb"
#define S(n) sel_getUid(n)
static id call0(id o, const char *s) { return [o respondsToSelector:S(s)] ? ((id (*)(id, SEL))objc_msgSend)(o, S(s)) : nil; }
static void call1(id o, const char *s, id v) { if ([o respondsToSelector:S(s)]) ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), v); }

static NSString *bundleOf(NSDictionary *e) { NSString *b = e[@"bundle"]; if (![b isKindOfClass:NSString.class]) return nil; NSString *p = e[@"bundlePath"];
	for (NSString *q in @[p ? [JB stringByAppendingPathComponent:p] : @"", p ?: @"", [NSString stringWithFormat:@"%@/Library/PreferenceBundles/%@.bundle", JB, b]])
		if (q.length && [NSFileManager.defaultManager fileExistsAtPath:q]) return q;
	return nil; }

// a plist with "items" only: PSListController reads it as its specifiers
static NSArray *itemsOf(id self, SEL c) { Ivar v = class_getInstanceVariable([self class], "_specifiers"); NSArray *had = object_getIvar(self, v); if (had) return had;
	NSDictionary *d = objc_getAssociatedObject(self, "items"); NSArray *(*make)(id, id, id, id, id, NSMutableArray **) = dlsym(RTLD_DEFAULT, "SpecifiersFromPlist"); NSString *title = nil; id ident = nil;
	NSArray *(*make10)(NSDictionary *, id, id, NSString *, NSBundle *, NSString **, NSString **, id, NSMutableArray **) = (void *)make;
	NSArray *s = make10 && d ? make10(d, nil, self, @"", NSBundle.mainBundle, &title, (NSString **)&ident, self, NULL) : @[]; object_setIvar(self, v, (__bridge id)CFBridgingRetain(s)); return s; }

@interface SapphireTweaks : UITableViewController { NSMutableArray<NSDictionary *> *rows; } @end
@implementation SapphireTweaks
- (void)viewDidLoad { [super viewDidLoad]; self.title = @"Tweaks"; self.navigationController.navigationBar.prefersLargeTitles = YES;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:self action:@selector(done)];
	rows = [NSMutableArray array]; NSString *root = JB @"/Library/PreferenceLoader/Preferences";
	for (NSString *f in [NSFileManager.defaultManager enumeratorAtPath:root]) { if (![f.pathExtension isEqual:@"plist"]) continue;
		NSString *p = [root stringByAppendingPathComponent:f]; NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:p]; if (![d isKindOfClass:NSDictionary.class]) continue;
		NSDictionary *e = [d[@"entry"] isKindOfClass:NSDictionary.class] ? d[@"entry"] : nil; if (!e && !d[@"items"]) continue;
		[rows addObject:@{@"entry": e ?: @{}, @"plist": d, @"name": [e[@"label"] ?: d[@"title"] ?: f.stringByDeletingPathExtension description], @"dir": p.stringByDeletingLastPathComponent}]; }
	[rows sortUsingComparator:^(NSDictionary *a, NSDictionary *b) { return [a[@"name"] localizedCaseInsensitiveCompare:b[@"name"]]; }]; }
- (void)done { [self.navigationController dismissViewControllerAnimated:YES completion:nil]; }
- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return rows.count; }
- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s { return rows.count ? nil : @"No installed tweak has settings."; }
- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)i {
	UITableViewCell *c = [t dequeueReusableCellWithIdentifier:@"t"] ?: [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:@"t"]; NSDictionary *r = rows[i.row], *e = r[@"entry"];
	c.textLabel.text = r[@"name"]; c.accessoryType = UITableViewCellAccessoryDisclosureIndicator; UIImage *m = nil; NSString *b = bundleOf(e), *n = [e[@"icon"] isKindOfClass:NSString.class] ? e[@"icon"] : nil;
	if (n) { if (b) m = [UIImage imageNamed:n inBundle:[NSBundle bundleWithPath:b] compatibleWithTraitCollection:nil] ?: [UIImage imageWithContentsOfFile:[b stringByAppendingPathComponent:n]]; if (!m) m = [UIImage imageWithContentsOfFile:[r[@"dir"] stringByAppendingPathComponent:n]]; }
	if (!m) m = [UIImage systemImageNamed:@"puzzlepiece.extension.fill"];
	CGSize z = CGSizeMake(29, 29); c.imageView.image = [[[UIGraphicsImageRenderer alloc] initWithSize:z] imageWithActions:^(UIGraphicsImageRendererContext *x) { [[UIBezierPath bezierPathWithRoundedRect:CGRectMake(0, 0, 29, 29) cornerRadius:7] addClip]; [m drawInRect:CGRectMake(0, 0, 29, 29)]; }];
	return c; }
- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)i { [t deselectRowAtIndexPath:i animated:YES]; NSString *why = nil;
	@try { why = [self open:rows[i.row]]; } @catch (NSException *x) { why = x.description; }
	if (why) { UIAlertController *a = [UIAlertController alertControllerWithTitle:rows[i.row][@"name"] message:why preferredStyle:UIAlertControllerStyleAlert]; [a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]]; [self presentViewController:a animated:YES completion:nil]; } }
- (NSString *)open:(NSDictionary *)r { NSDictionary *e = r[@"entry"]; NSString *b = bundleOf(e); Class k = Nil; NSBundle *n = nil;
	if (b) { n = [NSBundle bundleWithPath:b]; NSError *err = nil; if (![n loadAndReturnError:&err]) return [NSString stringWithFormat:@"Its panel does not load: %@", err.localizedDescription];
		k = [e[@"detail"] isKindOfClass:NSString.class] ? NSClassFromString(e[@"detail"]) : Nil; if (!k) k = n.principalClass; if (!k) return @"Its panel has no controller."; }
	else if ([r[@"plist"][@"items"] isKindOfClass:NSArray.class]) { k = NSClassFromString(@"SapphireItems"); if (!k) { k = objc_allocateClassPair(NSClassFromString(@"PSListController"), "SapphireItems", 0); class_addMethod(k, S("specifiers"), (IMP)itemsOf, "@@:"); objc_registerClassPair(k); } }
	else return @"Its panel is not installed.";
	Class P = NSClassFromString(@"PSSpecifier"); id sp = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(P, S("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"), r[@"name"], nil, NULL, NULL, k, 1, Nil);
	for (NSString *p in e) ((void (*)(id, SEL, id, id))objc_msgSend)(sp, S("setProperty:forKey:"), e[p], p);
	if (n) ((void (*)(id, SEL, id, id))objc_msgSend)(sp, S("setProperty:forKey:"), n, @"pl_bundle"), ((void (*)(id, SEL, id, id))objc_msgSend)(sp, S("setProperty:forKey:"), n.bundlePath, @"lazy-bundle");
	UIViewController *v = [k new]; if (!v) return @"Its controller could not be made."; if (!b) objc_setAssociatedObject(v, "items", r[@"plist"], OBJC_ASSOCIATION_RETAIN);
	call1(v, "setRootController:", self.navigationController); call1(v, "setParentController:", self); call1(v, "setSpecifier:", sp); if (!v.title.length) v.title = r[@"name"];
	[self.navigationController pushViewController:v animated:YES]; return nil; }
@end

static void (*oldAppear)(id, SEL, BOOL);
static void openTweaks(UIViewController *from) { Class R = NSClassFromString(@"PSRootController"); SapphireTweaks *t = [[SapphireTweaks alloc] initWithStyle:UITableViewStyleInsetGrouped]; UINavigationController *n = nil;
	@try { if (R) { n = ((id (*)(id, SEL, id, id))objc_msgSend)([R alloc], S("initWithTitle:identifier:"), @"Tweaks", @"com.sapphire.tweaks"); [n setViewControllers:@[t] animated:NO]; } } @catch (id x) { n = nil; }
	if (!n) n = [[UINavigationController alloc] initWithRootViewController:t]; n.modalPresentationStyle = UIModalPresentationFullScreen; [from presentViewController:n animated:YES completion:nil]; }
static void newAppear(UIViewController *s, SEL c, BOOL a) { oldAppear(s, c, a); UINavigationController *n = s.navigationController;
	if (!n || n.viewControllers.firstObject != s || ![NSStringFromClass(s.class) containsString:@"NavigationStackHostingController"] || objc_getAssociatedObject(s, "tweaks")) return;
	objc_setAssociatedObject(s, "tweaks", @1, OBJC_ASSOCIATION_RETAIN); __weak UIViewController *w = s;
	UIBarButtonItem *i = [[UIBarButtonItem alloc] initWithPrimaryAction:[UIAction actionWithTitle:@"Tweaks" image:nil identifier:nil handler:^(UIAction *x) { UIViewController *v = w; if (v) openTweaks(v); }]];
	s.navigationItem.pinnedTrailingGroup = i.creatingFixedGroup; }
__attribute__((constructor)) static void go(void) { void (*h)(Class, SEL, IMP, IMP *) = dlsym(RTLD_DEFAULT, "MSHookMessageEx"); if (!h) { void *l = dlopen("/var/jb/usr/lib/libellekit.dylib", RTLD_NOW); h = l ? dlsym(l, "MSHookMessageEx") : NULL; }
	if (h) h(UIViewController.class, @selector(viewDidAppear:), (IMP)newAppear, (IMP *)&oldAppear); }
