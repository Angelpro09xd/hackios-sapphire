// Fluidez.dylib: SpringBoard's home screen with the same picture for fewer pixels (measured on an Adreno 610 with Lab and
// arcturus.live). Each is a key of com.sapphire.fluidez.plist, YES when it is not there:
//   labels     an icon's name: its shadow a plain dark image, not one that reads the screen under it (2 ms of 13)
//   widgets    a widget's rim of glass left out (1.8 ms with two of them)
//   difuminado the home screen behind an opening or closing app darkened only, not blurred as well (6 ms of 24)
//   genio      an application that opens or closes scaled only, not bent like a sheet: bent, it is drawn aside at full size, given its
//              mipmaps and laid over a mesh each frame (13 ms of 25 as it closes)
//   estirado   the Control Center's modules not stretched by the speed they are pulled at: 38 % of the main thread as it opens
//   avisos     the wallpaper told of the notification centre's way in thirds, not at each step (each some 4 ms, twice a step)
//   quieto     the home screen behind the Control Center a picture of it, taken by the window server as the Control Center comes: drawn
//              anew in each frame it took 7 to 10 ms of the GPU, with nothing in it that changed
//   detras     the same behind an application that opens or closes: a picture of the home screen at rest, taken beforehand. Drawn anew
//              in each frame the home screen took 8 to 12 ms of the GPU there, a hundred draws of which none changed
//   reloj      the Clock's icon's second hand steps once a second, its own other way, and does not sweep: ten frames a second of the
//              whole home screen for it, a quarter of a processor at rest
//   home       the home screen kept as it is behind an app: taken down when one opened, it was put together again, 200 ms of the
//              main thread, the moment a finger began to close the app
#import <notify.h>
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <IOSurface/IOSurfaceRef.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>

@interface CALayer (Multiply) @property CGColorRef contentsMultiplyColor; @end
static NSDictionary *prefs;
static void note(NSString *t) { FILE *f = fopen("/var/mobile/tmp/fluidez.txt", "a"); if (f) { fprintf(f, "%.3f %s\n", CACurrentMediaTime(), t.UTF8String); fclose(f); } }
static BOOL on(NSString *k) { id v = prefs[k]; return v ? [v boolValue] : YES; }
static void hook(Class c, SEL s, IMP now, IMP *old) {
	static void (*msg)(Class, SEL, IMP, IMP *); if (!msg) msg = dlsym(dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_NOW), "MSHookMessageEx");
	if (!c || !class_getInstanceMethod(c, s) || !msg) { os_log(OS_LOG_DEFAULT, "fluidez: nothing to change at %{public}s %{public}s", c ? class_getName(c) : "(no class)", sel_getName(s)); return; }
	msg(c, s, now, old);
}
// --- names
static CGColorRef dark(void) { static CGColorRef c; if (!c) c = CGColorRetain([UIColor colorWithWhite:0 alpha:1].CGColor); return c; }
static void plain(UIView *v) {
	static Ivar shadow; if (!shadow) shadow = class_getInstanceVariable(object_getClass(v), "_shadowView"); if (!shadow) return;
	CALayer *l = [(UIView *)object_getIvar(v, shadow) layer];
	if (l.filters.count) { l.filters = nil; l.contentsMultiplyColor = dark(); l.opacity = 0.35; }
}
static void (*oldShadow)(id, SEL); static void newShadow(id s, SEL c) { oldShadow(s, c); plain(s); }
static void (*oldLayout)(id, SEL); static void newLayout(id s, SEL c) { oldLayout(s, c); plain(s); }
// --- widgets
static void (*oldRim)(UIView *, SEL); static void newRim(UIView *s, SEL c) { oldRim(s, c); s.hidden = YES; }
// --- the blur behind an application that opens or closes
static void (*oldBlur)(UIView *, SEL); static void newBlur(UIView *s, SEL c) { oldBlur(s, c); s.hidden = YES; }
// --- the sheet
static void (*oldGenie)(id, SEL, id, NSInteger, id); static void newGenie(id s, SEL c, id how, NSInteger mode, id done) { oldGenie(s, c, nil, mode, done); }
// --- the home screen
static void (*oldNeed)(id, SEL, id, NSUInteger); static void newNeed(id s, SEL c, id why, NSUInteger how) {
	oldNeed(s, c, why, how); static BOOL kept; if (kept) return; kept = YES; oldNeed(s, c, @"Fluidez", 0); note(@"the home screen is kept"); }
static void cover(void);
static void (*oldBack)(id, SEL, NSUInteger); static void newBack(id s, SEL c, NSUInteger how) { double t = CACurrentMediaTime(); cover(); oldBack(s, c, how); note([NSString stringWithFormat:@"home put back, %lu: %.0f ms; for %@", (unsigned long)how, (CACurrentMediaTime() - t) * 1e3, [[s valueForKey:@"_contentRequiringReasons"] allObjects]]); }
// --- the wallpaper behind the notification centre: its program takes 10 to 25 ms for each step it is told of and is told of a hundred a
// second, so it drew one place as the finger let go and the last one 200 ms after the sheet had come to rest: a jump. While a sheet moves
// it is told nothing: pulled down over the home screen the wallpaper stays where it is; sent up (the lock screen's too) it is told of the
// home screen's place, and again, as what comes while the program is being stopped is not drawn until it next runs
static double quiet; static __weak id poster; static unsigned turn;
static BOOL silent(void) { return quiet != 0 && CACurrentMediaTime() - quiet < 6; }
// (once the screen has been off the wallpaper is at the lock screen's place without having been told, and stays there if it is told the end
// alone, or 0 and at once the end: that time, until the sheet has gone, it is told everything)
static BOOL slept; static void sleeps(void) { static int k; notify_register_dispatch("com.apple.springboard.hasBlankedScreen", &k, dispatch_get_main_queue(), ^(int x) { uint64_t off = 0; notify_get_state(x, &off); if (off) slept = YES; }); }
static void (*oldProgress)(id, SEL, double); static void newProgress(id s, SEL c, double x) { poster = s; if (slept || !silent()) oldProgress(s, c, x); }
static void tell(double x) { if (poster) oldProgress(poster, sel_getUid("setUnlockProgress:"), x); }
static void later(double when, unsigned of, double x) { dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(when * 1e9)), dispatch_get_main_queue(), ^{ if (turn == of) tell(x); }); }
static void (*oldCommit)(id, SEL, BOOL, BOOL); static void newCommit(id s, SEL c, BOOL up, BOOL how) {
	if (slept) { turn++; quiet = 0; oldCommit(s, c, up, how); return; }
	quiet = CACurrentMediaTime(); unsigned t = ++turn; if (!up) { tell(1); later(0.15, t, 0.998); later(0.35, t, 1); } oldCommit(s, c, up, how); }
// the notifications coming over an application, or going from it: the home screen, which nobody is to see there, is drawn with all its icons
// between the two (25 ms a frame). Not while they move
static UIWindow *windowOf(const char *name); static BOOL shown(const char *name); static __weak CALayer *homeOff; static unsigned homeTurn;
static void homeBack(void) { homeTurn++; CALayer *l = homeOff; if (!l) return; homeOff = nil; [CATransaction begin]; [CATransaction setDisableActions:YES]; l.opacity = 1; [CATransaction commit]; }
static void homeAway(BOOL up) { if (!on(@"sobreapp") || homeOff) return; UIWindow *w = windowOf("SBHomeScreenWindow"); CALayer *l = w.rootViewController.view.layer; static BOOL over; BOOL app = shown("SBMainSwitcherWindow") || (!up && over); if (up) over = app; static int said; /* (going away, the applications' window is not there yet: as it was when they came) */ if (said++ < 6) note([NSString stringWithFormat:@"notifications over %s: home %s, opacity %.1f", app ? "an application" : "the home screen", w.hidden ? "hidden" : "shown", l.opacity]);
	if (!app || !l || l.opacity != 1) return; homeOff = l; [CATransaction begin]; [CATransaction setDisableActions:YES]; l.opacity = 0; [CATransaction commit]; unsigned t = ++homeTurn;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ if (t == homeTurn) homeBack(); }); }
static void (*oldEnd)(id, SEL, BOOL); static void newEnd(id s, SEL c, BOOL up) { oldEnd(s, c, up); homeBack(); if (slept) { if (!up) slept = NO; quiet = 0; return; } if (!quiet) return; quiet = 0; if (!up) { tell(0.999); later(0.05, turn, 1); } }
static void (*oldBegin)(id, SEL, BOOL); static void newBegin(id s, SEL c, BOOL up) { homeAway(!up); quiet = CACurrentMediaTime(); turn++; oldBegin(s, c, up); }
// --- what each costs: how often it was called and how long it took, noted once it has been left alone for a second
struct cost { const char *what; unsigned calls, made; double ms; unsigned turn; };
static void spent(struct cost *k, double from, BOOL made) { k->calls++; k->made += made; k->ms += (CACurrentMediaTime() - from) * 1e3; unsigned t = ++k->turn;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ if (k->turn == t) { note([NSString stringWithFormat:@"%s: %u calls, %u made, %.0f ms", k->what, k->calls, k->made, k->ms]); k->calls = k->made = 0; k->ms = 0; } }); }
// --- the Control Center's stretch
static void nothing(id s, SEL c) { }
// --- a progress told in steps: its ends at once, a third of the way since the last one told, and whatever it stopped at
struct thin { struct cost cost; double told, last; unsigned turn; void (*old)(id, SEL, double); };
static void thinly(struct thin *t, id s, SEL c, double x) { double from = CACurrentMediaTime(); BOOL now = x <= 0 || x >= 1 || fabs(x - t->told) >= 0.33; if (x == t->told) now = NO; t->last = x; unsigned mine = ++t->turn;
	if (now) { t->told = x; t->old(s, c, x); } else if (x != t->told) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ if (t->turn == mine && t->told != x) { t->told = x; t->old(s, c, x); } });
	spent(&t->cost, from, now); }
static struct thin T1 = { { "wallpaper animation" }, -1 }, T2 = { { "active variant" }, -1 };
static void newAnim(id s, SEL c, double x) { thinly(&T1, s, c, x); } static void newVariant(id s, SEL c, double x) { thinly(&T2, s, c, x); }
static struct cost bar = { "home bar" }, hour = { "date and time" }, dash = { "dash board told" };
static void (*oldBar)(id, SEL, CGPoint, double); static void newBar(id s, SEL c, CGPoint p, double k) { double t = CACurrentMediaTime(); static CGPoint at; static double was; BOOL same = CGPointEqualToPoint(p, at) && k == was; at = p; was = k; if (!same) oldBar(s, c, p, k); spent(&bar, t, !same); }
static void (*oldHour)(id, SEL); static void newHour(id s, SEL c) { double t = CACurrentMediaTime(); oldHour(s, c); spent(&hour, t, YES); }
static void (*oldDash)(id, SEL); static double dashAt; static BOOL dashDue;
static void tellDash(id s, SEL c) { double t = CACurrentMediaTime(); dashAt = t; oldDash(s, c); spent(&dash, t, YES); }
static void newDash(id s, SEL c) { double t = CACurrentMediaTime(); if (!on(@"avisos") || t - dashAt >= 0.1) { tellDash(s, c); return; } spent(&dash, t, NO); if (dashDue) return; dashDue = YES;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ dashDue = NO; tellDash(s, c); }); }
// --- the home screen's picture
static UIWindow *still; static BOOL wanted; static unsigned stillTurn; static void leave(NSString *why); static void forget(void);
@interface FluidezStill : UIView @end
@implementation FluidezStill
- (void)traitCollectionDidChange:(UITraitCollection *)was { [super traitCollectionDidChange:was]; if (was && was.userInterfaceStyle != self.traitCollection.userInterfaceStyle) { leave(@"light or dark"); forget(); } }
@end
static UIWindow *windowOf(const char *name) { Class c = objc_getClass(name); for (UIScene *k in UIApplication.sharedApplication.connectedScenes) if ([k isKindOfClass:UIWindowScene.class]) for (UIWindow *w in ((UIWindowScene *)k).windows) if ([w isMemberOfClass:c]) return w; return nil; }
static BOOL shown(const char *name) { UIWindow *w = windowOf(name); return w && !w.hidden; }
static void leave(NSString *why) { wanted = NO; stillTurn++; if (!still || still.hidden) return; still.hidden = YES; still.rootViewController.view.layer.contents = nil; note([@"picture away: " stringByAppendingString:why]); }
// (the server's words are told apart by their address, not by what they say: its own)
static NSString *named(NSString *n) { void *p = dlsym(RTLD_DEFAULT, [@"kCASnapshot" stringByAppendingString:n].UTF8String); return p ? *(__unsafe_unretained NSString **)p : n; }
static UIWindow *pictureWindow(UIWindowScene *scene, double level, double by) { UIWindow *w = [[UIWindow alloc] initWithWindowScene:scene]; w.windowLevel = level; w.userInteractionEnabled = NO; UIViewController *c = [UIViewController new]; c.view = [[FluidezStill alloc] initWithFrame:w.bounds];
	c.view.opaque = YES; @try { [c.view.layer setValue:@YES forKey:@"contentsOpaque"]; } @catch (id e) { note(@"no contentsOpaque"); } c.view.layer.contentsScale = by; w.rootViewController = c; return w; }
// the wallpaper and the home screen as the window server has them now, handed over on the main thread (nil: it could not)
static BOOL grab(BOOL icons, void (^got)(id surface, double ms)) {
	UIWindow *home = windowOf("SBHomeScreenWindow"), *wall = windowOf("_SBWallpaperSecureWindow"); if (!home || home.hidden || !wall || shown("SBCoverSheetWindow") || shown("SBMainSwitcherWindow")) return NO;
	static bool (*snap)(mach_port_t, CFDictionaryRef); static CGColorSpaceRef space; if (!snap) snap = dlsym(RTLD_DEFAULT, "CARenderServerSnapshot"); if (!snap) return NO;
	NSMutableArray *others = [NSMutableArray array];
	for (UIScene *k in UIApplication.sharedApplication.connectedScenes) if ([k isKindOfClass:UIWindowScene.class]) for (UIWindow *w in ((UIWindowScene *)k).windows) if ((w != home || !icons) && w != wall) { unsigned c = ((unsigned (*)(id, SEL))objc_msgSend)(w, sel_getUid("_contextId")); if (c) [others addObject:@{ named(@"ContextId"): @(c) }]; }
	CGSize z = home.bounds.size; double by = home.screen.scale; int wide = lround(z.width * by), high = lround(z.height * by), row = (wide * 4 + 255) & ~255;
	if (!space) space = CGColorSpaceCreateWithName(home.traitCollection.displayGamut == UIDisplayGamutP3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
	double t = CACurrentMediaTime();
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
		IOSurfaceRef to = IOSurfaceCreate((__bridge CFDictionaryRef)@{ @"IOSurfaceWidth": @(wide), @"IOSurfaceHeight": @(high), @"IOSurfaceBytesPerElement": @4, @"IOSurfaceBytesPerRow": @(row), @"IOSurfaceAllocSize": @(row * high), @"IOSurfacePixelFormat": @(0x42475241u) });
		bool ok = false;
		if (to) { CFPropertyListRef hue = CGColorSpaceCopyPropertyList(space); if (hue) { IOSurfaceSetValue(to, CFSTR("IOSurfaceColorSpace"), hue); CFRelease(hue); }
			ok = snap(0, (__bridge CFDictionaryRef)@{ named(@"Mode"): named(@"ModeExcludeContextList"), named(@"ContextList"): others, named(@"DisplayName"): @"LCD", named(@"Destination"): (__bridge id)to }); }
		double took = (CACurrentMediaTime() - t) * 1e3; id s = ok ? (__bridge id)to : nil; if (to) CFRelease(to);
		dispatch_async(dispatch_get_main_queue(), ^{ got(s, took); }); });
	return YES; }
static void take(void) {
	UIWindow *home = windowOf("SBHomeScreenWindow"); UIWindowScene *scene = home.windowScene; double by = home.screen.scale; unsigned mine = stillTurn + 1;
	if (!grab(YES, ^(id to, double took) {
			note([NSString stringWithFormat:@"picture %d: %.0f ms%s", to != nil, took, wanted && stillTurn == mine ? "" : ", late"]);
			if (to && wanted && stillTurn == mine && !shown("SBMainSwitcherWindow") && !shown("SBCoverSheetWindow")) {
				if (!still) still = pictureWindow(scene, -1.5, by);
				still.rootViewController.view.layer.contents = to; still.hidden = NO; } })) { note(@"no picture: not at the home screen"); return; }
	wanted = YES; stillTurn = mine; }
// --- the picture behind an application: taken at rest, once a second looked whether it is still that of the page shown
static UIWindow *behind; static id rest; static long restPage; static double restAt; static BOOL resting;
// where each application's icon is in the picture, and the wallpaper alone: the icon an application goes back to is not to be there as
// well as on its way. A piece of the wallpaper is laid over it
static NSDictionary<NSString *, NSValue *> *places, *found; static id bare; static double bareAt; static CALayer *patch;
static void icons(UIView *v, UIWindow *w, NSMutableDictionary *to) { static Class c; if (!c) c = objc_getClass("SBIconView"); if (v.hidden || v.alpha < 0.01) return;
	if ([v isKindOfClass:c]) { id i = ((id (*)(id, SEL))objc_msgSend)(v, sel_getUid("icon")); if (![i respondsToSelector:sel_getUid("applicationBundleID")]) return; NSString *b = ((id (*)(id, SEL))objc_msgSend)(i, sel_getUid("applicationBundleID")); if (!b) return;
		CGRect r = [v convertRect:((CGRect (*)(id, SEL))objc_msgSend)(v, sel_getUid("iconImageFrame")) toView:w]; if (CGRectIntersectsRect(r, w.bounds) && r.size.width < 100) to[b] = @(r); return; }
	for (UIView *x in v.subviews) icons(x, w, to); }
static NSArray<NSString *> *front(void) { NSMutableArray *a = [NSMutableArray array]; id (*ask)(id, SEL) = (void *)objc_msgSend; Class c = objc_getClass("SBApplicationController"); if (!c) return a;
	for (id x in ask(ask(c, sel_getUid("sharedInstance")), sel_getUid("runningApplications"))) { id p = ask(x, sel_getUid("processState")); if (p && ((BOOL (*)(id, SEL))objc_msgSend)(p, sel_getUid("isForeground"))) { NSString *b = ask(x, sel_getUid("bundleIdentifier")); if (b) [a addObject:b]; } } return a; }
static void cover(void) { if (!behind || behind.hidden || !bare) return; [CATransaction begin]; [CATransaction setDisableActions:YES]; CALayer *in = behind.rootViewController.view.layer;
	if (!patch) { patch = [CALayer layer]; [in addSublayer:patch]; } patch.sublayers = nil; patch.hidden = NO; CGSize z = behind.bounds.size;
	for (NSString *b in front()) { NSValue *r = places[b]; if (!r) continue; CGRect q = CGRectInset(r.CGRectValue, -1, -1); CALayer *l = [CALayer layer]; l.contents = bare; l.contentsRect = CGRectMake(q.origin.x / z.width, q.origin.y / z.height, q.size.width / z.width, q.size.height / z.height); l.frame = q; [patch addSublayer:l]; }
	static int said; if (said++ < 4) note([NSString stringWithFormat:@"in front: %@; covered %lu of %lu", [front() componentsJoinedByString:@" "], (unsigned long)patch.sublayers.count, (unsigned long)places.count]); [CATransaction commit]; }
static long pageNow(void) { static id m; if (!m) { id c = ((id (*)(id, SEL))objc_msgSend)(objc_getClass("SBIconController"), sel_getUid("sharedInstance")); if ([c respondsToSelector:sel_getUid("iconManager")]) m = ((id (*)(id, SEL))objc_msgSend)(c, sel_getUid("iconManager")); if (!m) return -1; }
	BOOL (*is)(id, SEL) = (void *)objc_msgSend; if (is(m, sel_getUid("hasOpenFolder")) || is(m, sel_getUid("isEditing")) || is(m, sel_getUid("isScrolling"))) return -1; return ((long (*)(id, SEL))objc_msgSend)(m, sel_getUid("currentIconListIndex")); }
// (Spotlight's blur is in the home screen's own window: the picture would come before it)
static BOOL spot; static BOOL searching(void) { return spot; }
static void controls(void);
static void look(BOOL now) { controls(); if (resting || UIApplication.sharedApplication.applicationState == UIApplicationStateBackground || shown("SBMainSwitcherWindow") || shown("SBCoverSheetWindow") || (still && !still.hidden) || searching()) return;
	long p = pageNow(); if (p < 0 || p > 1000 || (rest && !now && p == restPage && CACurrentMediaTime() - restAt < 30)) return;
	static double quietAt; static long quietPage = -2; if (!now && quietPage != p) { quietPage = p; quietAt = CACurrentMediaTime(); return; } (void)quietAt;
	NSMutableDictionary *at = [NSMutableDictionary dictionary]; icons(windowOf("SBHomeScreenWindow"), windowOf("SBHomeScreenWindow"), at); found = at;
	if (!bare || CACurrentMediaTime() - bareAt > 600) grab(NO, ^(id to, double took) { if (to) { bare = to; bareAt = CACurrentMediaTime(); } });
	resting = YES; if (!grab(YES, ^(id to, double took) { resting = NO; if (to && pageNow() == p && !shown("SBMainSwitcherWindow") && !shown("SBCoverSheetWindow")) { rest = to; places = found; restPage = p; restAt = CACurrentMediaTime(); static int said; if (said++ < 5) note([NSString stringWithFormat:@"at rest, page %ld: %.0f ms", p, took]); } })) resting = NO; }
static void lookLater(void) { static unsigned turn; unsigned t = ++turn; dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 600 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ if (t == turn) look(YES); }); }
// the home screen itself, wholly under the picture, is not drawn meanwhile (the glass of its dock and search pill, 4 to 6 ms a frame of nothing seen)
static __weak CALayer *homeUnder; static void homeSeen(BOOL yes) { CALayer *l = yes ? homeUnder : windowOf("SBHomeScreenWindow").rootViewController.view.layer; if (!l || (!yes && (!on(@"tapada") || l.opacity != 1))) return;
	homeUnder = yes ? nil : l; [CATransaction begin]; [CATransaction setDisableActions:YES]; l.opacity = yes ? 1 : 0; [CATransaction commit]; }
static void putBehind(void) { if (searching()) return; long p = pageNow(); if (!rest || (p >= 0 && p != restPage)) { note([NSString stringWithFormat:@"nothing to put behind: page %ld, had %ld", p, restPage]); return; }
	UIWindow *home = windowOf("SBHomeScreenWindow"); if (!behind) behind = pictureWindow(home.windowScene, -1.6, home.screen.scale); behind.rootViewController.view.layer.contents = rest; behind.hidden = NO; homeSeen(NO); patch.hidden = YES; dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ cover(); }); }
static void forget(void) { rest = bare = nil; }
static void takeBehind(void) { homeSeen(YES); if (behind && !behind.hidden) { behind.hidden = YES; behind.rootViewController.view.layer.contents = nil; } }
static void (*oldCome)(id, SEL); static void newCome(id s, SEL c) { oldCome(s, c); take(); }
static void (*oldGone)(id, SEL); static void newGone(id s, SEL c) { leave(@"closed"); oldGone(s, c); }
// Spotlight: under its blur the picture, and the icons themselves not drawn (ninety draws, 8 to 11 ms, in each frame of the search field, the
// keyboard and the suggestions, all of it blurred)
static UIWindow *under; static NSArray<UIView *> *iconsOff; static UIView *find(UIView *v, Class c, int deep) { if ([v isKindOfClass:c]) return v; if (deep) for (UIView *x in v.subviews) { UIView *r = find(x, c, deep - 1); if (r) return r; } return nil; }
static void underSearch(BOOL yes) { if (!yes) { for (UIView *v in iconsOff) v.layer.hidden = NO; iconsOff = nil; if (under) { under.hidden = YES; under.rootViewController.view.layer.contents = nil; } return; }
	if (iconsOff || !rest || !bare || !on(@"buscar") || pageNow() != restPage || shown("SBMainSwitcherWindow") || shown("SBCoverSheetWindow")) return; UIWindow *home = windowOf("SBHomeScreenWindow");
	UIView *v = find(home, objc_getClass("SBIconScrollView"), 7), *d = find(home, objc_getClass("SBDockView"), 7); if (!v || !d) { note(@"no icons to leave out"); return; }
	if (!under) under = pictureWindow(home.windowScene, -2.5, home.screen.scale); // the dock and the search pill stay: their glass bends what is under it, so there only the wallpaper goes
	CALayer *in = under.rootViewController.view.layer; static CALayer *low; if (!low) { low = [CALayer layer]; [in addSublayer:low]; } CGSize z = under.bounds.size; UIView *pill = find(home, objc_getClass("SBFolderScrollAccessoryView"), 7);
	CGFloat y = CGRectGetMinY([d convertRect:d.bounds toView:nil]); if (pill) y = MIN(y, CGRectGetMinY([pill convertRect:pill.bounds toView:nil])); if (y < z.height / 2) { note(@"dock not at the bottom"); return; }
	low.contents = bare; low.contentsRect = CGRectMake(0, y / z.height, 1, 1 - y / z.height); low.frame = CGRectMake(0, y, z.width, z.height - y);
	in.contents = rest; under.hidden = NO; iconsOff = @[ v ]; for (UIView *x in iconsOff) x.layer.hidden = YES; }
static void (*oldSpot)(id, SEL, BOOL); static void newSpot(id v, SEL c, BOOL a) { spot = YES; [CATransaction begin]; [CATransaction setDisableActions:YES]; underSearch(YES); [CATransaction commit]; static int said; if (said++ < 4) note([NSString stringWithFormat:@"search comes, icons out: %d", iconsOff != nil]); oldSpot(v, c, a); }
static void (*oldSpotGone)(id, SEL, BOOL); static void newSpotGone(id v, SEL c, BOOL a) { oldSpotGone(v, c, a); spot = NO; [CATransaction begin]; [CATransaction setDisableActions:YES]; underSearch(NO); [CATransaction commit]; static int said; if (said++ < 4) note(@"search gone"); }
// An icon tapped: the application's window begins to grow a quarter of a second later (the transaction is that much work for the main
// thread). The icon itself grows from now on, by the window server, which waits for nobody
static void (*oldTapped)(id, SEL, UIView *, long); static void newTapped(id m, SEL c, UIView *v, long flags) {
	SEL im = sel_getUid("_iconImageView"); UIView *p = on(@"crece") && [v respondsToSelector:im] ? ((id (*)(id, SEL))objc_msgSend)(v, im) : nil;
	if (p.window && !UIAccessibilityIsReduceMotionEnabled()) { CAKeyframeAnimation *g = [CAKeyframeAnimation animationWithKeyPath:@"transform.scale"]; g.values = @[ @1, @1.09, @1 ]; g.keyTimes = @[ @0, @0.6, @1 ]; g.duration = 0.55;
		g.timingFunctions = @[ [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut], [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut] ]; [p.layer addAnimation:g forKey:@"sapphire.grow"]; [CATransaction flush]; static int said; if (said++ < 2) note(@"icon grows"); }
	oldTapped(m, c, v, flags); }
// The Control Center comes with all its buttons fading in: under an opacity of less than one each piece of glass is drawn aside first, twice the
// work (20 ms a frame for 10). The fade is made short instead of as long as the whole gesture
static void quickAlpha(id v, SEL c, CGFloat a) { struct objc_super up = { v, UIView.class }; CGFloat to = a >= 1 ? 1 : a <= 0.12 ? 0 : MIN(1, (a - 0.12) / 0.2); void (*set)(struct objc_super *, SEL, CGFloat) = (void *)objc_msgSendSuper; static int said; if (said++ < 12) note([NSString stringWithFormat:@"controls %.2f -> %.2f, in %.2f s", a, to, UIView.inheritedAnimationDuration]);
	if (UIView.inheritedAnimationDuration <= 0) { set(&up, c, to); return; }
	[UIView animateWithDuration:0.1 delay:0 options:UIViewAnimationOptionOverrideInheritedDuration | UIViewAnimationOptionOverrideInheritedCurve | UIViewAnimationOptionOverrideInheritedOptions | UIViewAnimationOptionBeginFromCurrentState | UIViewAnimationOptionCurveLinear animations:^{ struct objc_super u = { v, UIView.class }; set(&u, c, to); } completion:nil]; }
static void quickControls(UIView *folder) { static Class q; if (!q) { q = objc_allocateClassPair(UIView.class, "SapphireQuickView", 0); class_addMethod(q, @selector(setAlpha:), (IMP)quickAlpha, "v24@0:8d16"); objc_registerClassPair(q); }
	Class list = objc_getClass("CCUIIconListView"); for (UIView *v in folder.subviews) if (object_getClass(v) == UIView.class && list && find(v, list, 3)) { object_setClass(v, q); note(@"controls: a quick fade"); } }
static void (*oldControls)(UIView *, SEL); static void newControls(UIView *v, SEL c) { oldControls(v, c); quickControls(v); }
static void controls(void) { static BOOL done; if (done || !on(@"control")) return; Class c = objc_getClass("ControlCenterUI.IconListRootFolderView"); if (!c) return; done = YES; hook(c, @selector(layoutSubviews), (IMP)newControls, (IMP *)&oldControls); note(@"controls: hooked"); }
static void changes(UIWindow *w, BOOL h) { if (!on(@"detras")) return; static Class a; if (!a) a = objc_getClass("SBMainSwitcherWindow"); static int said; if (said++ < 12) note([NSString stringWithFormat:@"%s %s", object_getClassName(w), h ? "goes" : "comes"]);
	if ([w isKindOfClass:a]) { if (h) { takeBehind(); lookLater(); } else if (!shown("SBCoverSheetWindow")) putBehind(); }
	else { if (!h) takeBehind(); else if (shown("SBMainSwitcherWindow")) putBehind(); else lookLater(); } }
static void (*oldKey)(UIWindow *, SEL); static void newKey(UIWindow *w, SEL c) { static Class a, b; if (!a) a = objc_getClass("SBMainSwitcherWindow"), b = objc_getClass("SBCoverSheetWindow"); if (w.hidden && ([w isKindOfClass:a] || [w isKindOfClass:b])) changes(w, NO); oldKey(w, c); }
static void (*oldForced)(UIWindow *, SEL, BOOL, BOOL); static void newForced(UIWindow *w, SEL c, BOOL h, BOOL f) { static Class a, b; if (!a) a = objc_getClass("SBMainSwitcherWindow"), b = objc_getClass("SBCoverSheetWindow"); if (w.hidden != h && ([w isKindOfClass:a] || [w isKindOfClass:b])) changes(w, h); oldForced(w, c, h, f); }
// a finger on the home screen while the picture is still before it (the last of an application's closing): the home screen itself again
static void (*oldEvent)(UIWindow *, SEL, UIEvent *); static void newEvent(UIWindow *w, SEL c, UIEvent *e) { if (behind && !behind.hidden) { static Class a; if (!a) a = objc_getClass("SBHomeScreenWindow"); if ([w isKindOfClass:a]) takeBehind(); } oldEvent(w, c, e); }
static UIView *(*oldHit)(UIWindow *, SEL, CGPoint, UIEvent *); static UIView *newHit(UIWindow *w, SEL c, CGPoint p, UIEvent *e) { if (homeUnder && e.type == UIEventTypeTouches) { static Class a; if (!a) a = objc_getClass("SBHomeScreenWindow"); if ([w isKindOfClass:a]) takeBehind(); } return oldHit(w, c, p, e); }
static void (*oldHide)(UIWindow *, SEL, BOOL); static void newHide(UIWindow *w, SEL c, BOOL h) { if (!h && wanted) { static Class a, b; if (!a) a = objc_getClass("SBMainSwitcherWindow"), b = objc_getClass("SBCoverSheetWindow"); if ([w isKindOfClass:a] || [w isKindOfClass:b]) leave(@"something else comes"); } 
	static Class a, b; if (!a) a = objc_getClass("SBMainSwitcherWindow"), b = objc_getClass("SBCoverSheetWindow");
	if ([w isKindOfClass:a] || [w isKindOfClass:b]) changes(w, h);
	oldHide(w, c, h); }
static BOOL no(id s, SEL c) { return NO; }
// --- Apple's own lighter ways, for its modest devices: which ones, com.sapphire.fluidez says (numbers: the quality told, 100 the best, 10 the least)
static long level(NSString *k, long d) { id v = prefs[k]; return v ? [v longValue] : d; }
static void modest(Class c, const char *name, long to) { SEL s = sel_getUid(name); Method m = class_getInstanceMethod(c, s); if (!m) { note([NSString stringWithFormat:@"modest: no %s", name]); return; }
	char t[8] = ""; method_getReturnType(m, t, sizeof t); id who = class_isMetaClass(c) ? (id)UIDevice.class : (id)UIDevice.currentDevice; long now = [who isKindOfClass:UIDevice.class] || who == (id)UIDevice.class ? (t[0] == 'B' ? ((BOOL (*)(id, SEL))objc_msgSend)(who, s) : ((long (*)(id, SEL))objc_msgSend)(who, s)) : -1;
	note([NSString stringWithFormat:@"modest: %s says %ld, told %ld", name, now, to]); if (to < 0) return; static IMP was[16]; static int n; if (n == 16) return;
	hook(c, s, t[0] == 'B' ? imp_implementationWithBlock(^BOOL(id me) { return to != 0; }) : imp_implementationWithBlock(^long(id me) { return to; }), &was[n++]); }
static void (*oldLibrary)(UIViewController *, SEL); static void newLibrary(UIViewController *v, SEL c) { oldLibrary(v, c); Ivar i = class_getInstanceVariable(object_getClass(v), "_needsLowQualityBackgroundEffects"); if (i) *((BOOL *)(__bridge void *)v + ivar_getOffset(i)) = YES; }
static void modestly(void) { Class d = UIDevice.class; long blur = level(@"calidad_sbf", -1), all = level(@"calidad_todo", -1), low = level(@"modesto", -1);
	if (level(@"biblioteca", 0)) hook(objc_getClass("SBHLibrarySearchController"), @selector(viewDidLoad), (IMP)newLibrary, (IMP *)&oldLibrary);
	modest(d, "sbf_animatedBlurRadiusGraphicsQuality", level(@"calidad_radio", blur)); modest(d, "sbf_featherBlurGraphicsQuality", level(@"calidad_borde", blur)); modest(d, "sbf_homescreenBlurGraphicsQuality", level(@"calidad_inicio", blur));
	modest(d, "sbf_homescreenFolderBackgroundGraphicsQuality", level(@"calidad_carpeta", blur)); modest(d, "sbf_homeGrabberGraphicsQuality", level(@"calidad_barra", blur));
	modest(d, "_graphicsQuality", all); modest(object_getClass(d), "_isLowEnd", low); }
// going behind (or under the notifications) an application is asked for its picture in every guise at once -- light, dark, ... --, laying itself out anew
// for each, while the movement is on
static NSArray *(*oldAsk)(id, SEL, id, id, id); static NSArray *newAsk(id s, SEL c, id h, id set, id how) { NSArray *a = oldAsk(s, c, h, set, how);
	if (on(@"unacaptura")) for (id x in a) { Ivar i = class_getInstanceVariable(object_getClass(x), "_userInterfaceStyle"); if (i) *(NSUInteger *)((char *)(__bridge void *)x + ivar_getOffset(i)) = 0; } // (0: the one it wears)
	static int said; if (said++ < 8) for (id x in a) note([NSString stringWithFormat:@"picture asked, %lu: %@", (unsigned long)a.count, x]); return a; }
__attribute__((constructor)) static void go(void) {
	prefs = [NSDictionary dictionaryWithContentsOfFile:@"/var/mobile/Library/Preferences/com.sapphire.fluidez.plist"];
	if (on(@"labels")) { Class c = objc_getClass("PLKLegibilityView"); hook(c, sel_getUid("_updateShadowViewForLegibilityChanges"), (IMP)newShadow, (IMP *)&oldShadow); hook(c, @selector(layoutSubviews), (IMP)newLayout, (IMP *)&oldLayout); }
	if (on(@"widgets")) hook(objc_getClass("ChronoUIServices.CHUISSolariumEffectView"), @selector(didMoveToWindow), (IMP)newRim, (IMP *)&oldRim);
	if (on(@"difuminado")) hook(objc_getClass("SBHomeScreenBackdropView"), @selector(didMoveToWindow), (IMP)newBlur, (IMP *)&oldBlur);
	if (on(@"genio")) hook(objc_getClass("SBFluidSwitcherItemContainer"), sel_getUid("setGenieAttributes:mode:completion:"), (IMP)newGenie, (IMP *)&oldGenie);
	if (on(@"home")) hook(objc_getClass("SBHomeScreenController"), sel_getUid("beginRequiringContentForReason:options:"), (IMP)newNeed, (IMP *)&oldNeed);
	hook(objc_getClass("SBHomeScreenController"), sel_getUid("restoreContentWithOptions:"), (IMP)newBack, (IMP *)&oldBack);
	if (on(@"fondo")) { Class c = objc_getClass("SBCoverSheetPrimarySlidingViewController");
		hook(objc_getClass("PBUIPosterViewController"), sel_getUid("setUnlockProgress:"), (IMP)newProgress, (IMP *)&oldProgress);
		if (oldProgress) { sleeps(); hook(c, sel_getUid("_endTransitionToAppeared:"), (IMP)newEnd, (IMP *)&oldEnd); hook(c, sel_getUid("_beginTransitionFromAppeared:"), (IMP)newBegin, (IMP *)&oldBegin);
			if (oldEnd && oldBegin) hook(c, sel_getUid("_commitTransitionToAppeared:animated:"), (IMP)newCommit, (IMP *)&oldCommit); } }
	if (on(@"estirado")) { static IMP was[2]; Class c = objc_getClass("CCUIOverlayStatusBarPresentationProvider"); hook(c, sel_getUid("_setUpStretchSources"), (IMP)nothing, &was[0]); hook(c, sel_getUid("_applyPageStretch"), (IMP)nothing, &was[1]); }
	if (on(@"avisos")) { Class c = objc_getClass("SBWallpaperController"); hook(c, sel_getUid("updateWallpaperAnimationWithProgress:"), (IMP)newAnim, (IMP *)&T1.old); hook(c, sel_getUid("updateActiveVariantTransitionProgress:"), (IMP)newVariant, (IMP *)&T2.old); }
	hook(objc_getClass("CSHomeAffordanceViewController"), sel_getUid("setHomeAffordanceOffset:scale:"), (IMP)newBar, (IMP *)&oldBar);
	hook(objc_getClass("CSCoverSheetViewController"), sel_getUid("_updateDateTimeView"), (IMP)newHour, (IMP *)&oldHour);
	hook(objc_getClass("SBCoverSheetPresentationManager"), sel_getUid("_tellDashBoardOurAppearanceChanged"), (IMP)newDash, (IMP *)&oldDash);
	if (on(@"quieto")) { Class c = objc_getClass("SBControlCenterController"); hook(c, sel_getUid("_willPresent"), (IMP)newCome, (IMP *)&oldCome); hook(c, sel_getUid("_didDismiss"), (IMP)newGone, (IMP *)&oldGone); hook(UIWindow.class, sel_getUid("setHidden:"), (IMP)newHide, (IMP *)&oldHide); }
	if (on(@"detras")) { static dispatch_source_t t; t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue()); dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), NSEC_PER_SEC, 200 * NSEC_PER_MSEC); dispatch_source_set_event_handler(t, ^{ look(NO); }); dispatch_resume(t);
		if (!oldHide) hook(UIWindow.class, sel_getUid("setHidden:"), (IMP)newHide, (IMP *)&oldHide);
		if (class_getInstanceMethod(UIWindow.class, sel_getUid("_setHidden:forced:"))) hook(UIWindow.class, sel_getUid("_setHidden:forced:"), (IMP)newForced, (IMP *)&oldForced); else hook(UIWindow.class, @selector(makeKeyAndVisible), (IMP)newKey, (IMP *)&oldKey);
		hook(UIWindow.class, @selector(sendEvent:), (IMP)newEvent, (IMP *)&oldEvent); hook(UIWindow.class, @selector(hitTest:withEvent:), (IMP)newHit, (IMP *)&oldHit); }
	if (on(@"crece")) hook(objc_getClass("SBHIconManager"), sel_getUid("iconTapped:modifierFlags:"), (IMP)newTapped, (IMP *)&oldTapped);
	if (on(@"detras")) { Class c = objc_getClass("SBHomeScreenSpotlightViewController"); hook(c, @selector(viewWillAppear:), (IMP)newSpot, (IMP *)&oldSpot); hook(c, @selector(viewDidDisappear:), (IMP)newSpotGone, (IMP *)&oldSpotGone); }
	if (on(@"reloj")) { static IMP was; hook(objc_getClass("SBHClockApplicationIconImageView"), sel_getUid("sweepsSecondHand"), (IMP)no, &was); }
	/* no cellular network in this system: each time the idle timer is set again (ten times an app opened) SpringBoard asks CommCenter,
	 * main thread waiting, whether an emergency call is awaited back; it never is */
	modestly();
	hook(objc_getClass("SBPhoneSceneSnapshotRequestStrategy"), sel_getUid("snapshotRequestsForSceneHandle:settings:snapshotRequestContext:"), (IMP)newAsk, (IMP *)&oldAsk);
	if (on(@"telefonia")) { static IMP was; hook(objc_getClass("SBTelephonyManager"), sel_getUid("isInEmergencyCallbackMode"), (IMP)no, &was); }
	note(@"in");
}
