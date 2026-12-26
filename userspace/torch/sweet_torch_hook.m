#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <notify.h>
#import <stdio.h>
#import <string.h>
#import <sys/socket.h>
#import <sys/un.h>
#import <unistd.h>

#define SOCK_PATH "/var/tmp/sweet-torch.sock"
#define BL_STATE_PATH "/var/local/sweet-brightness"

static float g_torch_level = 0.0f;
static float g_bl_level = 0.75f;

static void load_initial_bl(void) {
    FILE *f = fopen(BL_STATE_PATH, "r");
    if (!f) return;
    float v = 0.75f;
    if (fscanf(f, "%f", &v) == 1 && v >= 0.0f && v <= 1.0f)
        g_bl_level = v;
    fclose(f);
}

static void send_cmd(char kind, float lvl) {
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, SOCK_PATH, sizeof(sa.sun_path) - 1);
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%c %.3f", kind, lvl);
    sendto(s, buf, (size_t)n, MSG_DONTWAIT, (struct sockaddr *)&sa, sizeof(sa));
    close(s);
}

/* ---- AVFlashlight hooks ---- */
static BOOL hook_hasFlashlight(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static BOOL hook_isAvailable(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static BOOL hook_isOverheated(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static BOOL hook_beamWidthControlSupported(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static float hook_flashlightLevel(id self, SEL _cmd) { (void)self; (void)_cmd; return g_torch_level; }

static BOOL hook_turnPowerOn(id self, SEL _cmd, NSError **err) {
    (void)self; (void)_cmd;
    if (err) *err = nil;
    return YES;
}

static void hook_turnPowerOff(id self, SEL _cmd) {
    (void)_cmd;
    if (g_torch_level != 0.0f) {
        [self willChangeValueForKey:@"flashlightLevel"];
        g_torch_level = 0.0f;
        send_cmd('t', 0.0f);
        [self didChangeValueForKey:@"flashlightLevel"];
    } else {
        send_cmd('t', 0.0f);
    }
}

static BOOL hook_setFlashlightLevel(id self, SEL _cmd, float level, NSError **err) {
    (void)_cmd;
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    [self willChangeValueForKey:@"flashlightLevel"];
    g_torch_level = level;
    send_cmd('t', level);
    [self didChangeValueForKey:@"flashlightLevel"];
    if (err) *err = nil;
    return YES;
}

/* ---- CCUIDisplayModuleViewController hooks ---- */
static BOOL hook_canAdjustBrightness(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return YES;
}

static float hook_backlightLevel(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return g_bl_level;
}

static void hook_setBacklightLevel(id self, SEL _cmd, float level) {
    (void)self; (void)_cmd;
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    g_bl_level = level;
    send_cmd('b', level);
}

static void replace_im(Class cls, const char *name, IMP imp, const char *types) {
    SEL sel = sel_registerName(name);
    Method m = class_getInstanceMethod(cls, sel);
    if (m) method_setImplementation(m, imp);
    else class_addMethod(cls, sel, imp, types);
}

static void replace_cm(Class cls, const char *name, IMP imp, const char *types) {
    Class meta = object_getClass(cls);
    SEL sel = sel_registerName(name);
    Method m = class_getClassMethod(cls, sel);
    if (m) method_setImplementation(m, imp);
    else class_addMethod(meta, sel, imp, types);
}

/* ---- AMOLED Punch-Hole Light-Shield Overlay (shown while Front Camera is active) ---- */
static UIWindow *g_punchWin = nil;

static void set_punch_shield(BOOL visible) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (visible && !g_punchWin) {
            UIWindowScene *targetScene = nil;
            for (UIScene *sc in [UIApplication sharedApplication].connectedScenes) {
                if ([sc isKindOfClass:[UIWindowScene class]]) {
                    targetScene = (UIWindowScene *)sc;
                    break;
                }
            }
            CGRect sb = targetScene ? targetScene.coordinateSpace.bounds : [UIScreen mainScreen].bounds;
            UIWindow *w = targetScene
                ? [[UIWindow alloc] initWithWindowScene:targetScene]
                : [[UIWindow alloc] initWithFrame:sb];
            w.frame = sb;
            w.windowLevel = 100000.0;
            w.backgroundColor = [UIColor clearColor];
            w.userInteractionEnabled = NO;
            w.rootViewController = [[UIViewController alloc] init];
            w.rootViewController.view.backgroundColor = [UIColor clearColor];
            w.rootViewController.view.userInteractionEnabled = NO;

            /* Redmi Note 10 Pro (sweet) punch-hole: centered horizontally, y~19.5pt, 34x34pt pure OLED black */
            CGFloat sz = 34.0;
            UIView *dot = [[UIView alloc] initWithFrame:CGRectMake((sb.size.width - sz) * 0.5, 19.5 - sz * 0.5, sz, sz)];
            dot.backgroundColor = [UIColor blackColor];
            dot.layer.cornerRadius = sz * 0.5;
            dot.clipsToBounds = YES;
            dot.userInteractionEnabled = NO;
            [w.rootViewController.view addSubview:dot];
            w.alpha = 0.0;
            w.hidden = YES;
            g_punchWin = w;
        }
        if (!g_punchWin) return;
        if (visible) {
            g_punchWin.hidden = NO;
            [UIView animateWithDuration:0.15 animations:^{ g_punchWin.alpha = 1.0; }];
        } else {
            [UIView animateWithDuration:0.15 animations:^{ g_punchWin.alpha = 0.0; } completion:^(BOOL fin) {
                (void)fin;
                if (g_punchWin.alpha < 0.05) g_punchWin.hidden = YES;
            }];
        }
    });
}

__attribute__((constructor))
static void sweet_torch_hook_init(void) {
    load_initial_bl();
    int tokOn = 0, tokOff = 0;
    notify_register_dispatch("com.sweet.frontcam.on", &tokOn, dispatch_get_main_queue(), ^(int t) { (void)t; set_punch_shield(YES); });
    notify_register_dispatch("com.sweet.frontcam.off", &tokOff, dispatch_get_main_queue(), ^(int t) { (void)t; set_punch_shield(NO); });
    dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture", RTLD_LAZY);
    Class fl = objc_getClass("AVFlashlight");
    if (fl) {
        replace_cm(fl, "hasFlashlight", (IMP)hook_hasFlashlight, "B16@0:8");
        replace_im(fl, "isAvailable", (IMP)hook_isAvailable, "B16@0:8");
        replace_im(fl, "isOverheated", (IMP)hook_isOverheated, "B16@0:8");
        replace_im(fl, "beamWidthControlSupported", (IMP)hook_beamWidthControlSupported, "B16@0:8");
        replace_im(fl, "flashlightLevel", (IMP)hook_flashlightLevel, "f16@0:8");
        replace_im(fl, "turnPowerOnWithError:", (IMP)hook_turnPowerOn, "B24@0:8^@16");
        replace_im(fl, "turnPowerOff", (IMP)hook_turnPowerOff, "v16@0:8");
        replace_im(fl, "setFlashlightLevel:withError:", (IMP)hook_setFlashlightLevel, "B28@0:8f16^@20");
    }

    dlopen("/System/Library/ControlCenter/Bundles/DisplayModule.bundle/DisplayModule", RTLD_LAZY);
    Class dm = objc_getClass("CCUIDisplayModuleViewController");
    if (dm) {
        replace_im(dm, "_canAdjustBrightness", (IMP)hook_canAdjustBrightness, "B16@0:8");
        replace_im(dm, "_backlightLevel", (IMP)hook_backlightLevel, "f16@0:8");
        replace_im(dm, "currentBrightness", (IMP)hook_backlightLevel, "f16@0:8");
        replace_im(dm, "_setBacklightLevel:", (IMP)hook_setBacklightLevel, "v20@0:8f16");
    }
}
