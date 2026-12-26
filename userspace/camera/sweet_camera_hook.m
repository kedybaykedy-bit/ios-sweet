/*
 * sweet_camera_hook.m — Enables stock Apple Camera.app on Redmi Note 10 Pro (sweet)
 * Forces single-camera Wide (Back + Front) capabilities in CAMCaptureCapabilities
 * and logs AVCaptureSession activity for diagnostics.
 */
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#import <stdarg.h>
#import <stdio.h>
#import <unistd.h>

#define SWEET_CAMAPP_VERBOSE 0
static FILE *g_log = NULL;
static void clog(const char *fmt, ...) {
#if SWEET_CAMAPP_VERBOSE
    if (!g_log) {
        g_log = fopen("/var/tmp/sweet-camera-app.log", "a");
        if (g_log) setvbuf(g_log, NULL, _IONBF, 0);
    }
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    fprintf(g_log, "\n");
    va_end(ap);
#else
    (void)fmt;
#endif
}

static BOOL ret_NO(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static BOOL ret_YES(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static BOOL ret_NO_4(id self, SEL _cmd, long a, long b, long c, long d) {
    (void)self; (void)_cmd; (void)a; (void)b; (void)c; (void)d;
    return NO;
}
static BOOL ret_NO_2(id self, SEL _cmd, long a, long b) {
    (void)self; (void)_cmd; (void)a; (void)b;
    return NO;
}

static IMP g_origAddInput = NULL;
static IMP g_origAddOutput = NULL;
static IMP g_origStartRunning = NULL;
static IMP g_origSetPreset = NULL;

static void hook_addInput(id self, SEL _cmd, AVCaptureInput *inp) {
    clog("AVCaptureSession(%p) addInput: %s", self, inp ? [[inp description] UTF8String] : "nil");
    typedef void (*OrigFn)(id, SEL, id);
    if (g_origAddInput) ((OrigFn)g_origAddInput)(self, _cmd, inp);
}

static void hook_addOutput(id self, SEL _cmd, AVCaptureOutput *outp) {
    const char *cname = outp ? object_getClassName(outp) : "nil";
    if (cname && (strcmp(cname, "AVCaptureVideoThumbnailOutput") == 0 ||
                  strcmp(cname, "AVCaptureMetadataOutput") == 0)) {
        clog("AVCaptureSession(%p) SKIPPING unsupported output: %s", self, cname);
        return;
    }
    clog("AVCaptureSession(%p) addOutput: %s", self, outp ? [[outp description] UTF8String] : "nil");
    typedef void (*OrigFn)(id, SEL, id);
    if (g_origAddOutput) ((OrigFn)g_origAddOutput)(self, _cmd, outp);
}

static void hook_startRunning(id self, SEL _cmd) {
    AVCaptureSession *s = (AVCaptureSession *)self;
    clog("AVCaptureSession(%p) startRunning: preset=%s inputs=%lu outputs=%lu",
         self, s.sessionPreset ? s.sessionPreset.UTF8String : "nil",
         (unsigned long)s.inputs.count, (unsigned long)s.outputs.count);
    for (AVCaptureInput *inp in s.inputs) {
        if ([inp isKindOfClass:[AVCaptureDeviceInput class]]) {
            AVCaptureDevice *dev = ((AVCaptureDeviceInput *)inp).device;
            clog("  input dev=%s zoom=%.2f activeFmt=%s",
                 dev.localizedName.UTF8String, (double)dev.videoZoomFactor,
                 [[dev.activeFormat description] UTF8String]);
        }
    }
    typedef void (*OrigFn)(id, SEL);
    if (g_origStartRunning) ((OrigFn)g_origStartRunning)(self, _cmd);
}

static void hook_setPreset(id self, SEL _cmd, AVCaptureSessionPreset p) {
    clog("AVCaptureSession(%p) setSessionPreset: %s -> forcing 640x480", self, p ? p.UTF8String : "nil");
    typedef void (*OrigFn)(id, SEL, id);
    if (g_origSetPreset) ((OrigFn)g_origSetPreset)(self, _cmd, AVCaptureSessionPreset640x480);
}

static IMP g_origSetGravity = NULL;
static void hook_setGravity(id self, SEL _cmd, AVLayerVideoGravity g) {
    clog("AVCaptureVideoPreviewLayer(%p) setVideoGravity: %s -> forcing ResizeAspect (bounds=%.0fx%.0f)",
         self, g ? g.UTF8String : "nil",
         (double)((CALayer *)self).bounds.size.width,
         (double)((CALayer *)self).bounds.size.height);
    typedef void (*OrigFn)(id, SEL, id);
    if (g_origSetGravity) ((OrigFn)g_origSetGravity)(self, _cmd, AVLayerVideoGravityResizeAspect);
}

static void hook_sel(Class cls, const char *name, IMP imp) {
    Method m = class_getInstanceMethod(cls, sel_registerName(name));
    if (m) method_setImplementation(m, imp);
}

__attribute__((constructor))
static void sweet_camera_hook_init(void) {
    clog("=== sweet_camera_hook loaded pid=%d ===", getpid());
    dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_NOW);

    Class capCls = objc_getClass("CAMCaptureCapabilities");
    if (capCls) {
        hook_sel(capCls, "isBackSuperWideSupported", (IMP)ret_NO);
        hook_sel(capCls, "isSuperWideSupported", (IMP)ret_NO);
        hook_sel(capCls, "isWideDualSupported", (IMP)ret_NO);
        hook_sel(capCls, "isDualSupported", (IMP)ret_NO);
        hook_sel(capCls, "isBackDualSupported", (IMP)ret_NO);
        hook_sel(capCls, "isFrontDualSupported", (IMP)ret_NO);
        hook_sel(capCls, "isFrontWideDualSupported", (IMP)ret_NO);
        hook_sel(capCls, "isBackTelephotoSupported", (IMP)ret_NO);
        hook_sel(capCls, "isSuperWideAutoMacroSupported", (IMP)ret_NO);
        hook_sel(capCls, "isLivePhotoSupported", (IMP)ret_NO);
        hook_sel(capCls, "isPortraitModeSupported", (IMP)ret_NO);
        hook_sel(capCls, "isNightModeSupported", (IMP)ret_NO);
        hook_sel(capCls, "isSpatialOverCaptureSupported", (IMP)ret_NO);
        hook_sel(capCls, "isDeferredProcessingSupported", (IMP)ret_NO);
        hook_sel(capCls, "smartStylesSupported", (IMP)ret_NO);
        hook_sel(capCls, "featureDevelopmentForceSingleCamera", (IMP)ret_YES);
        hook_sel(capCls, "isWideDualSupportedForMode:devicePosition:videoConfiguration:videoStabilizationStrength:", (IMP)ret_NO_4);
        hook_sel(capCls, "isDualDeviceDisparitySupportedForMode:devicePosition:", (IMP)ret_NO_2);
        hook_sel(capCls, "isNightModeSupportedForMode:device:", (IMP)ret_NO_2);
        clog("Hooked CAMCaptureCapabilities (single-camera Wide mode)");
    }

    Class sessCls = objc_getClass("AVCaptureSession");
    if (sessCls) {
        Method m1 = class_getInstanceMethod(sessCls, @selector(addInput:));
        if (m1) g_origAddInput = method_setImplementation(m1, (IMP)hook_addInput);
        Method m2 = class_getInstanceMethod(sessCls, @selector(addOutput:));
        if (m2) g_origAddOutput = method_setImplementation(m2, (IMP)hook_addOutput);
        Method m3 = class_getInstanceMethod(sessCls, @selector(startRunning));
        if (m3) g_origStartRunning = method_setImplementation(m3, (IMP)hook_startRunning);
        Method m4 = class_getInstanceMethod(sessCls, @selector(setSessionPreset:));
        if (m4) g_origSetPreset = method_setImplementation(m4, (IMP)hook_setPreset);
        clog("Hooked AVCaptureSession");
    }

    Class plCls = objc_getClass("AVCaptureVideoPreviewLayer");
    if (plCls) {
        Method mg = class_getInstanceMethod(plCls, @selector(setVideoGravity:));
        if (mg) g_origSetGravity = method_setImplementation(mg, (IMP)hook_setGravity);
        clog("Hooked AVCaptureVideoPreviewLayer setVideoGravity");
    }

    [[NSNotificationCenter defaultCenter] addObserverForName:AVCaptureSessionRuntimeErrorNotification
                                                      object:nil queue:nil
                                                  usingBlock:^(NSNotification *n) {
        NSError *e = n.userInfo[AVCaptureSessionErrorKey];
        clog("AVCaptureSession RUNTIME ERROR: %s", e ? e.description.UTF8String : "nil");
    }];
}
