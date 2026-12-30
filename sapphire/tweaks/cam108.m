// Camara108: a button in Camera.app for photographs of every pixel (108 MP back, 16 MP front); its state goes to cameracaptured by notify
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <notify.h>
#define NAME "local.sapphire.camera.full"
#define KEY @"SapphireFull"
static UIButton *boton; static BOOL frontal; static int tok=-1; static long modo;
static BOOL on(void){ id v=[NSUserDefaults.standardUserDefaults objectForKey:KEY]; return v?[v boolValue]:YES; }
static void tell(BOOL activa){ if(tok<0) notify_register_check(NAME,&tok); if(tok>=0){ notify_set_state(tok,activa&&on()); notify_post(NAME);} }
static void look(void){ if(!boton)return; boton.hidden=!(modo==0||modo==4||modo==6); BOOL e=on(); NSString *t=e?(frontal?@"16 MP":@"108 MP"):(frontal?@"7 MP":@"12 MP");
 [boton setTitle:t forState:UIControlStateNormal]; [boton setTitleColor:e?UIColor.systemYellowColor:UIColor.whiteColor forState:UIControlStateNormal]; }
@interface Boton108:NSObject @end
@implementation Boton108
+(void)toca{ [NSUserDefaults.standardUserDefaults setBool:!on() forKey:KEY]; look(); tell(YES); [[[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight] impactOccurred]; }
@end
static void put(void){ UIWindow *w=nil; for(UIScene *s in UIApplication.sharedApplication.connectedScenes) if([s isKindOfClass:UIWindowScene.class]) for(UIWindow *q in ((UIWindowScene*)s).windows) if(q.rootViewController&&q.windowLevel==UIWindowLevelNormal&&!w) w=q;
 if(!w)return; if(!boton){ boton=[UIButton buttonWithType:UIButtonTypeCustom]; boton.titleLabel.font=[UIFont systemFontOfSize:13 weight:UIFontWeightSemibold]; boton.backgroundColor=[UIColor colorWithWhite:0.25 alpha:0.6]; boton.layer.cornerRadius=15; [boton addTarget:Boton108.class action:@selector(toca) forControlEvents:UIControlEventTouchUpInside]; boton.accessibilityLabel=@"Resolution"; }
 UIView *v=w.rootViewController.view; if(boton.superview!=v)[v addSubview:boton]; [v bringSubviewToFront:boton]; boton.frame=CGRectMake(16,w.safeAreaInsets.top>40?w.safeAreaInsets.top+8:54,72,30); look(); }
static void (*o_add)(id,SEL,id); static void n_add(id s,SEL c,id i){ o_add(s,c,i); if([i isKindOfClass:AVCaptureDeviceInput.class]&&[((AVCaptureDeviceInput*)i).device hasMediaType:AVMediaTypeVideo]){ BOOL f=((AVCaptureDeviceInput*)i).device.position==AVCaptureDevicePositionFront; dispatch_async(dispatch_get_main_queue(),^{ frontal=f; put(); }); } }
static void (*o_cfg)(id,SEL,id); static void n_cfg(id s,SEL c,id g){ o_cfg(s,c,g); modo=((long(*)(id,SEL))objc_msgSend)(s,sel_registerName("_currentMode")); dispatch_async(dispatch_get_main_queue(),^{ look(); }); }
__attribute__((constructor)) static void ini(void){ Class vc=objc_getClass("CAMViewfinderViewController"); Method mc=vc?class_getInstanceMethod(vc,sel_registerName("_setCurrentGraphConfiguration:")):NULL; if(mc&&class_getInstanceMethod(vc,sel_registerName("_currentMode"))){ o_cfg=(void*)method_getImplementation(mc); method_setImplementation(mc,(IMP)n_cfg); } Class k=AVCaptureSession.class; const char *n[]={"addInput:","addInputWithNoConnections:"}; (void)n;
 Method m=class_getInstanceMethod(k,@selector(addInput:)); o_add=(void*)method_getImplementation(m); method_setImplementation(m,(IMP)n_add);
 static void (*o2)(id,SEL,id); Method m2=class_getInstanceMethod(k,@selector(addInputWithNoConnections:)); if(m2){ o2=(void*)method_getImplementation(m2); method_setImplementation(m2,imp_implementationWithBlock(^(id s,id i){ o2(s,@selector(addInputWithNoConnections:),i); if([i isKindOfClass:AVCaptureDeviceInput.class]&&[((AVCaptureDeviceInput*)i).device hasMediaType:AVMediaTypeVideo]){ BOOL f=((AVCaptureDeviceInput*)i).device.position==AVCaptureDevicePositionFront; dispatch_async(dispatch_get_main_queue(),^{ frontal=f; put(); }); } })); }
 NSNotificationCenter *c=NSNotificationCenter.defaultCenter; [c addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*x){ tell(YES); put(); dispatch_after(dispatch_time(0,1500000000),dispatch_get_main_queue(),^{put();}); }];
 [c addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*x){ tell(NO); }]; }
