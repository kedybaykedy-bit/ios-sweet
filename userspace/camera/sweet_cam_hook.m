/*
 * sweet_cam_hook.m — Injects virtual SweetCamera devices into iOS 26 cameracaptured
 * via CoreMediaIO CMIOExtensionDiscoverySession -> CMCapture FigCaptureCMIOExtension.
 *
 * Streams live frames from /var/tmp/sweet-cam.sock (Front IMX471 & Rear S5KHM2)
 * as native CVPixelBuffer (420v NV12) CMSampleBuffers into iOS AVFoundation!
 */
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#import <stdarg.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/socket.h>
#import <sys/un.h>
#import <unistd.h>

#define SOCK_PATH   "/var/tmp/sweet-cam.sock"
#define FRAME_MAGIC 0x5343414du

struct frame_hdr {
    uint32_t magic;
    uint16_t w;
    uint16_t h;
    uint32_t bytes;
};

#define SWEET_CAM_VERBOSE 0
static FILE *g_log = NULL;
static void hlog(const char *fmt, ...) {
#if SWEET_CAM_VERBOSE
    if (!g_log) {
        g_log = fopen("/var/tmp/sweet-cam-hook.log", "a");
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

static int read_all_fd(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* Convert portrait RGBA32 (sw x sh) -> landscape NV12 (420v) CVPixelBuffer (dw x dh, 90 deg CCW) */
static CVPixelBufferPoolRef g_nv12Pool = NULL;
static int g_nv12PoolW = 0, g_nv12PoolH = 0;

static CVPixelBufferRef create_nv12_from_rgba(const uint8_t *rgba, int sw, int sh, int dw, int dh) {
    if (!g_nv12Pool || g_nv12PoolW != dw || g_nv12PoolH != dh) {
        if (g_nv12Pool) { CVPixelBufferPoolRelease(g_nv12Pool); g_nv12Pool = NULL; }
        NSDictionary *pbAttrs = @{
            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
            (id)kCVPixelBufferWidthKey: @(dw),
            (id)kCVPixelBufferHeightKey: @(dh),
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        NSDictionary *poolAttrs = @{ (id)kCVPixelBufferPoolMinimumBufferCountKey: @(4) };
        if (CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                    (__bridge CFDictionaryRef)pbAttrs, &g_nv12Pool) == kCVReturnSuccess) {
            g_nv12PoolW = dw; g_nv12PoolH = dh;
        }
    }
    CVPixelBufferRef pb = NULL;
    CVReturn rc = g_nv12Pool
        ? CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, g_nv12Pool, &pb)
        : kCVReturnError;
    if (rc != kCVReturnSuccess || !pb) {
        NSDictionary *attrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        rc = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)dw, (size_t)dh,
                                 kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                 (__bridge CFDictionaryRef)attrs, &pb);
        if (rc != kCVReturnSuccess || !pb) return NULL;
    }

    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);

    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *yBase  = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t   yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint8_t *uvBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t   uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    for (int y = 0; y < dh; y++) {
        int sx = sw - 1 - (y * sw) / dh;
        if (sx < 0) sx = 0; if (sx >= sw) sx = sw - 1;
        uint8_t *yrow = yBase + (size_t)y * yStride;
        uint8_t *uvrow = ((y & 1) == 0) ? (uvBase + (size_t)(y >> 1) * uvStride) : NULL;
        for (int x = 0; x < dw; x++) {
            int sy = (x * sh) / dw;
            if (sy >= sh) sy = sh - 1;
            const uint8_t *p = rgba + ((size_t)sy * (size_t)sw + (size_t)sx) * 4u;
            int r = p[0], g = p[1], b = p[2];
            int Y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            if (Y < 16) Y = 16; if (Y > 235) Y = 235;
            yrow[x] = (uint8_t)Y;
            if (uvrow && (x & 1) == 0) {
                int U = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int V = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                if (U < 16) U = 16; if (U > 240) U = 240;
                if (V < 16) V = 16; if (V > 240) V = 240;
                uvrow[x]     = (uint8_t)U;
                uvrow[x + 1] = (uint8_t)V;
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

/* ---- SweetCMIOStream (implements CMIOExtensionSessionStream interface) ---- */
@interface SweetCMIOStream : NSObject {
    NSUUID *_streamID;
    NSString *_localizedName;
    NSArray *_formats;
    NSUInteger _activeFormatIndex;
    __weak id _delegate;
    BOOL _invalidated;
    char _camCmd; /* 'F' or 'R' */
    int _outW;
    int _outH;
    volatile int _streaming;
    int _sock;
    CMVideoFormatDescriptionRef _fmtDesc;
}
- (instancetype)initWithName:(NSString *)name uuid:(NSString *)uuidStr camCmd:(char)cmd w:(int)w h:(int)h;
@end

@implementation SweetCMIOStream

- (instancetype)initWithName:(NSString *)name uuid:(NSString *)uuidStr camCmd:(char)cmd w:(int)w h:(int)h {
    self = [super init];
    if (!self) return nil;
    _localizedName = [name copy];
    _streamID = [[NSUUID alloc] initWithUUIDString:uuidStr];
    _camCmd = cmd;
    _outW = w;
    _outH = h;
    _sock = -1;
    _activeFormatIndex = 0;

    CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                   kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                   w, h, NULL, &_fmtDesc);
    Class fmtCls = objc_getClass("CMIOExtensionStreamFormat");
    if (fmtCls && _fmtDesc) {
        CMTime minDur = CMTimeMake(1, 30);
        CMTime maxDur = CMTimeMake(1, 15);
        typedef id (*FmtFn)(id, SEL, CMFormatDescriptionRef, CMTime, CMTime, NSArray *);
        id fmt = ((FmtFn)objc_msgSend)(fmtCls,
            sel_registerName("streamFormatWithFormatDescription:maxFrameDuration:minFrameDuration:validFrameDurations:"),
            _fmtDesc, maxDur, minDur, nil);
        _formats = fmt ? @[fmt] : @[];
    } else {
        _formats = @[];
    }
    return self;
}

- (void)dealloc {
    _streaming = 0;
    if (_sock >= 0) { close(_sock); _sock = -1; }
    if (_fmtDesc) { CFRelease(_fmtDesc); _fmtDesc = NULL; }
}

- (NSUUID *)streamID { return _streamID; }
- (NSString *)localizedName { return _localizedName; }
- (NSInteger)direction { return 0; } /* CMIOExtensionStreamDirectionSource */
- (NSInteger)clockType { return 0; } /* CMIOExtensionStreamClockTypeHostTime */
- (id)customClockConfiguration { return nil; }
- (NSArray *)formats { return _formats; }
- (NSUInteger)activeFormatIndex { return _activeFormatIndex; }
- (void)setActiveFormatIndex:(NSUInteger)idx { _activeFormatIndex = idx; }
- (void)setActiveFormatIndex:(NSUInteger)idx reply:(void (^)(NSError *))reply {
    hlog("SweetCMIOStream(%c) setActiveFormatIndex:%lu", _camCmd, (unsigned long)idx);
    _activeFormatIndex = idx;
    if (reply) reply(nil);
}
- (uint32_t)activeFormatMediaType { return kCMMediaType_Video; }
- (BOOL)isInvalidated { return _invalidated; }
- (void)setInvalidated:(BOOL)v { _invalidated = v; }
- (id)delegate { return _delegate; }
- (void)setDelegate:(id)d {
    hlog("SweetCMIOStream(%c) setDelegate: %s (existing=%p)", _camCmd, d ? object_getClassName(d) : "nil", _delegate);
    if (!_delegate || !d) _delegate = d;
}
- (id)provider { return nil; }
- (NSSet *)availableProperties { return [NSSet set]; }
- (id)cachedPropertyStateForProperty:(NSString *)prop {
    hlog("SweetCMIOStream(%c) cachedProp: %s", _camCmd, prop.UTF8String);
    return nil;
}
- (NSDictionary *)cachedPropertyStatesForProperties:(NSSet *)props { return @{}; }
- (void)propertyStatesForProperties:(NSSet *)props reply:(void (^)(NSDictionary *, NSError *))reply {
    hlog("SweetCMIOStream(%c) propsForProps: %s", _camCmd, [[props description] UTF8String]);
    if (reply) reply(@{}, nil);
}
- (void)setPropertyValues:(NSDictionary *)vals reply:(void (^)(NSError *))reply {
    hlog("SweetCMIOStream(%c) setPropVals: %s", _camCmd, [[vals description] UTF8String]);
    if (reply) reply(nil);
}
- (void)completeTransaction {}

static __weak SweetCMIOStream *g_activeStream = nil;

- (void)startStream:(void (^)(NSError *))reply {
    hlog("SweetCMIOStream(%c) startStream!", _camCmd);
    SweetCMIOStream *prev = g_activeStream;
    if (prev && prev != self) {
        hlog("SweetCMIOStream(%c) preempting previous stream!", _camCmd);
        [prev stopStream:nil];
        usleep(40000);
    }
    g_activeStream = self;
    if (_streaming) {
        if (reply) reply(nil);
        return;
    }
    _streaming = 1;
    if (reply) reply(nil);

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) { hlog("socket err"); self->_streaming = 0; return; }
        struct sockaddr_un sun; memset(&sun, 0, sizeof(sun));
        sun.sun_family = AF_UNIX;
        strncpy(sun.sun_path, SOCK_PATH, sizeof(sun.sun_path) - 1);
        if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
            hlog("connect sweet-camd failed");
            close(fd); self->_streaming = 0; return;
        }
        self->_sock = fd;
        char c = self->_camCmd;
        (void)write(fd, &c, 1);

        size_t cap = 436 * 582 * 4;
        uint8_t *buf = malloc(cap);
        int sent = 0;
        while (self->_streaming && buf) {
            @autoreleasepool {
                struct frame_hdr hdr;
                if (read_all_fd(fd, &hdr, sizeof(hdr)) != 0) break;
                if (hdr.magic != FRAME_MAGIC || hdr.bytes == 0 || hdr.bytes > 4 * 1024 * 1024) break;
                if (hdr.bytes > cap) {
                    cap = hdr.bytes;
                    buf = realloc(buf, cap);
                    if (!buf) break;
                }
                if (read_all_fd(fd, buf, hdr.bytes) != 0) break;

                CVPixelBufferRef pb = create_nv12_from_rgba(buf, hdr.w, hdr.h, self->_outW, self->_outH);
                if (!pb) continue;
                CMSampleTimingInfo ti;
                memset(&ti, 0, sizeof(ti));
                ti.duration = CMTimeMake(1, 20);
                ti.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
                ti.decodeTimeStamp = kCMTimeInvalid;

                CMSampleBufferRef sbuf = NULL;
                OSStatus st = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true,
                                                                 NULL, NULL, self->_fmtDesc, &ti, &sbuf);
                CVPixelBufferRelease(pb);
                if (st == noErr && sbuf) {
                    id del = self->_delegate;
                    if (del) {
                        typedef void (*RxFn)(id, SEL, id, CMSampleBufferRef);
                        ((RxFn)objc_msgSend)(del, sel_registerName("stream:receivedSampleBuffer:"), self, sbuf);
                        if (++sent == 1 || (sent % 50) == 0)
                            hlog("SweetCMIOStream(%c) pushed %d frames to %s", self->_camCmd, sent, object_getClassName(del));
                    }
                    CFRelease(sbuf);
                }
            }
        }
        free(buf);
        if (self->_sock == fd) { close(fd); self->_sock = -1; }
        self->_streaming = 0;
        hlog("SweetCMIOStream(%c) stopped after %d frames", self->_camCmd, sent);
    });
}

- (void)stopStream:(void (^)(NSError *))reply {
    hlog("SweetCMIOStream(%c) stopStream!", _camCmd);
    _streaming = 0;
    if (_sock >= 0) {
        char q = 'Q';
        (void)write(_sock, &q, 1);
        shutdown(_sock, SHUT_RDWR);
        close(_sock);
        _sock = -1;
    }
    if (reply) reply(nil);
}

@end

/* ---- SweetCMIODevice (implements CMIOExtensionSessionDevice interface) ---- */
@interface SweetCMIODevice : NSObject {
    NSUUID *_deviceID;
    NSString *_localizedName;
    NSString *_modelID;
    NSString *_manufacturer;
    NSArray *_streams;
    __weak id _delegate;
    BOOL _invalidated;
    BOOL _runningSomewhere;
    int _controlPID;
    NSInteger _specialDeviceType;
}
- (instancetype)initWithName:(NSString *)name uuid:(NSString *)uuidStr stream:(SweetCMIOStream *)stream;
@end

@implementation SweetCMIODevice

- (instancetype)initWithName:(NSString *)name uuid:(NSString *)uuidStr stream:(SweetCMIOStream *)stream {
    self = [super init];
    if (!self) return nil;
    _localizedName = [name copy];
    _deviceID = [[NSUUID alloc] initWithUUIDString:uuidStr];
    _modelID = @"SweetCamera-SM7150";
    _manufacturer = @"Sweet";
    _streams = stream ? @[stream] : @[];
    _controlPID = -1;
    _specialDeviceType = 0;
    return self;
}

- (NSUUID *)deviceID { return _deviceID; }
- (NSString *)legacyDeviceID { return _deviceID.UUIDString; }
- (NSString *)localizedName { return _localizedName; }
- (NSString *)modelID { return _modelID; }
- (NSString *)manufacturer { return _manufacturer; }
- (NSArray *)streams { return _streams; }
- (id)provider { return nil; }
- (BOOL)isInvalidated { return _invalidated; }
- (void)setInvalidated:(BOOL)v { _invalidated = v; }
- (BOOL)isRunningSomewhere { return _runningSomewhere; }
- (void)setRunningSomewhere:(BOOL)v { _runningSomewhere = v; }
- (int)deviceControlPID { return _controlPID; }
- (void)setDeviceControlPID:(int)pid { _controlPID = pid; }
- (void)setDeviceControlPID:(int)pid reply:(void (^)(NSError *))reply {
    _controlPID = pid;
    if (reply) reply(nil);
}
- (NSInteger)specialDeviceType { return _specialDeviceType; }
- (void)setSpecialDeviceType:(NSInteger)t { _specialDeviceType = t; }
- (id)delegate { return _delegate; }
- (void)setDelegate:(id)d {
    hlog("SweetCMIODevice(%s) setDelegate: %s (existing=%p)", _localizedName.UTF8String, d ? object_getClassName(d) : "nil", _delegate);
    if (!_delegate || !d) _delegate = d;
}
- (NSSet *)availableProperties { return [NSSet set]; }
- (id)cachedPropertyStateForProperty:(NSString *)prop {
    hlog("SweetCMIODevice(%s) cachedProp: %s", _localizedName.UTF8String, prop.UTF8String);
    return nil;
}
- (NSDictionary *)cachedPropertyStatesForProperties:(NSSet *)props { return @{}; }
- (void)propertyStatesForProperties:(NSSet *)props reply:(void (^)(NSDictionary *, NSError *))reply {
    hlog("SweetCMIODevice(%s) propsForProps: %s", _localizedName.UTF8String, [[props description] UTF8String]);
    if (reply) reply(@{}, nil);
}
- (void)setPropertyValues:(NSDictionary *)vals reply:(void (^)(NSError *))reply {
    if (reply) reply(nil);
}
- (void)completeTransaction {}
- (void)unregister {}

@end

/* ---- Hooks ---- */
static NSArray *g_sweetDevices = nil;
static SweetCMIODevice *g_defaultSweetDevice = nil;
static IMP g_origVendorInit = NULL;
static IMP g_origVendorInit1 = NULL;
static IMP g_origVendorShared = NULL;
static IMP g_origDiscoveryDevices = NULL;
static IMP g_origBackings = NULL;

static void ensure_sweet_devices(void) {
    if (g_sweetDevices) return;
    SweetCMIOStream *frontStream = [[SweetCMIOStream alloc]
        initWithName:@"Front Camera"
                uuid:@"11111111-2222-3333-4444-555555555501"
              camCmd:'F' w:640 h:480];
    SweetCMIODevice *frontDev = [[SweetCMIODevice alloc]
        initWithName:@"Sweet Front Camera"
                uuid:@"11111111-2222-3333-4444-555555555511"
              stream:frontStream];

    SweetCMIOStream *rearStream = [[SweetCMIOStream alloc]
        initWithName:@"Back Camera"
                uuid:@"11111111-2222-3333-4444-555555555502"
              camCmd:'R' w:640 h:480];
    SweetCMIODevice *rearDev = [[SweetCMIODevice alloc]
        initWithName:@"Sweet Back Camera"
                uuid:@"11111111-2222-3333-4444-555555555512"
              stream:rearStream];

    SweetCMIOStream *defRear = [[SweetCMIOStream alloc]
        initWithName:@"Back Camera"
                uuid:@"11111111-2222-3333-4444-555555555503"
              camCmd:'R' w:640 h:480];
    SweetCMIOStream *defFront = [[SweetCMIOStream alloc]
        initWithName:@"Front Camera"
                uuid:@"11111111-2222-3333-4444-555555555504"
              camCmd:'F' w:640 h:480];
    g_defaultSweetDevice = [[SweetCMIODevice alloc]
        initWithName:@"Sweet BuiltIn Camera"
                uuid:@"11111111-2222-3333-4444-555555555510"
              stream:defRear];
    [g_defaultSweetDevice setValue:@[defRear, defFront] forKey:@"_streams"];

    g_sweetDevices = @[rearDev, frontDev];
    hlog("Created %lu SweetCMIODevices + defaultSweetDevice (640x480)", (unsigned long)g_sweetDevices.count);
}

static IMP g_origCopyDevForClient = NULL;
static IMP g_origCopyDevWithID = NULL;
static IMP g_origCopyStreamFromDev = NULL;
static IMP g_origCopyStreamsFromDev = NULL;

static void *hook_copyDevForClient(id self, SEL _cmd, int clientID, BOOL inform, int *errOut) {
    hlog("Vendor copyDeviceForClient:%d inform:%d -> forwarding to Back CMIO device!", clientID, inform);
    typedef void *(*ByIDFn)(id, SEL, NSString *, int, BOOL, int *);
    void *dev = ((ByIDFn)objc_msgSend)(self,
        sel_registerName("copyDeviceWithID:forClient:informClientWhenDeviceAvailableAgain:error:"),
        @"11111111-2222-3333-4444-555555555512", clientID, inform, errOut);
    hlog("  -> copyDeviceWithID returned %p (err=%d)", dev, errOut ? *errOut : 0);
    return dev;
}

static void *hook_copyDevWithID(id self, SEL _cmd, NSString *devID, int clientID, BOOL inform, int *errOut) {
    typedef void *(*OrigFn)(id, SEL, NSString *, int, BOOL, int *);
    void *dev = ((OrigFn)g_origCopyDevWithID)(self, _cmd, devID, clientID, inform, errOut);
    hlog("Vendor copyDeviceWithID:%s client:%d -> %p (err=%d)",
         devID ? devID.UTF8String : "nil", clientID, dev, errOut ? *errOut : 0);
    return dev;
}

static void *hook_copyStreamFromDev(id self, SEL _cmd, id dev, int pos, int devType, int prio, BOOL allowLoss, int *errOut) {
    typedef void *(*OrigFn)(id, SEL, id, int, int, int, BOOL, int *);
    void *st = ((OrigFn)g_origCopyStreamFromDev)(self, _cmd, dev, pos, devType, prio, allowLoss, errOut);
    hlog("Vendor copyStreamFromDevice:%p pos=%d type=%d -> %p (err=%d)",
         dev, pos, devType, st, errOut ? *errOut : 0);
    if (!st && dev && devType == 2 && (pos == 1 || pos == 2)) {
        NSArray *streams = [dev performSelector:@selector(streams)];
        if (streams.count > 0) {
            id picked = (pos == 2 && streams.count > 1) ? streams[1] : streams[0];
            st = (void *)CFBridgingRetain(picked);
            if (errOut) *errOut = 0;
            hlog("  -> fallback returning +1 stream %p (pos=%d)", st, pos);
        }
    }
    return st;
}

static void *hook_copyStreamsFromDev(id self, SEL _cmd, id dev, NSArray *positions, NSArray *devTypes, int prio, BOOL allowLoss, int *errOut) {
    typedef void *(*OrigFn)(id, SEL, id, NSArray *, NSArray *, int, BOOL, int *);
    void *sts = ((OrigFn)g_origCopyStreamsFromDev)(self, _cmd, dev, positions, devTypes, prio, allowLoss, errOut);
    hlog("Vendor copyStreamsFromDevice:%p pos=%s types=%s -> %p (err=%d)",
         dev, [[positions description] UTF8String], [[devTypes description] UTF8String],
         sts, errOut ? *errOut : 0);
    if ((!sts || [(__bridge NSArray *)sts count] == 0) && dev && positions.count == 1 && devTypes.count == 1) {
        int p0 = [positions[0] intValue];
        int t0 = [devTypes[0] intValue];
        if (t0 == 2 && (p0 == 1 || p0 == 2)) {
            NSArray *streams = [dev performSelector:@selector(streams)];
            if (streams.count > 0) {
                if (sts) CFRelease(sts);
                id picked = (p0 == 2 && streams.count > 1) ? streams[1] : streams[0];
                sts = (void *)CFBridgingRetain(@[picked]);
                if (errOut) *errOut = 0;
                hlog("  -> fallback returning +1 @[stream %p] (pos=%d)", picked, p0);
            }
        }
    }
    return sts;
}

typedef int32_t (*CmioCreateFn)(void *, void *, void *, void *);
static CmioCreateFn g_origCmioFn = NULL;

static id g_savedCmioArg1 = nil;

static int32_t sweet_cmio_device_create_wrapper(void *a0, void *a1, void *a2, void *a3) {
    id obj1 = (__bridge id)a1;
    hlog("cmioFn(a1=%p cls=%s desc=%.120s)", a1, obj1 ? object_getClassName(obj1) : "nil",
         obj1 ? [[obj1 description] UTF8String] : "nil");
    if (obj1 && !g_savedCmioArg1) g_savedCmioArg1 = obj1;
    int32_t rc = g_origCmioFn ? g_origCmioFn(a0, a1, a2, a3) : -1;
    hlog("cmioFn -> rc=%d out=%p", rc, a2 ? *(void **)a2 : NULL);
    return rc;
}

static int32_t sweet_default_device_create(void *a0, void *a1, void *a2, void *a3) {
    (void)a1; (void)a3;
    ensure_sweet_devices();
    @try {
        if (g_origCmioFn && g_savedCmioArg1 && a2) {
            int32_t rc = g_origCmioFn(a0, (__bridge void *)g_savedCmioArg1, a2, NULL);
            hlog("sweet_default_device_create(savedArg1) -> rc=%d figDev=%p", rc, *(void **)a2);
            return rc;
        }
    } @catch (NSException *ex) {
        hlog("sweet_default_device_create EXCEPTION: %s — %s",
             ex.name.UTF8String, ex.reason.UTF8String);
    }
    return -12784;
}

static void *hook_vendorInit(id self, SEL _cmd, void *defFn, void *cmioFn, id discSession) {
    Dl_info d1, d2;
    memset(&d1, 0, sizeof(d1)); memset(&d2, 0, sizeof(d2));
    if (defFn) dladdr(defFn, &d1);
    if (cmioFn) dladdr(cmioFn, &d2);
    hlog("BWFigCaptureDeviceVendor init3: defFn=%p(%s) cmioFn=%p(%s) disc=%s",
         defFn, d1.dli_sname ? d1.dli_sname : "?",
         cmioFn, d2.dli_sname ? d2.dli_sname : "?",
         discSession ? object_getClassName(discSession) : "nil");
    if (!defFn) {
        defFn = (void *)sweet_default_device_create;
        hlog("  -> Replaced NULL defFn with sweet_default_device_create=%p", defFn);
    }
    if (cmioFn && !g_origCmioFn) {
        g_origCmioFn = (CmioCreateFn)cmioFn;
        cmioFn = (void *)sweet_cmio_device_create_wrapper;
    }
    typedef void *(*OrigFn)(void *, SEL, void *, void *, id);
    void *r = ((OrigFn)g_origVendorInit)((__bridge void *)self, _cmd, defFn, cmioFn, discSession);
    hlog("BWFigCaptureDeviceVendor init3 returned %p", r);
    return r;
}

static void *hook_vendorInit1(id self, SEL _cmd, void *defFn) {
    Dl_info d1; memset(&d1, 0, sizeof(d1));
    if (defFn) dladdr(defFn, &d1);
    hlog("BWFigCaptureDeviceVendor init1: defFn=%p(%s)", defFn, d1.dli_sname ? d1.dli_sname : "?");
    if (!defFn) defFn = (void *)sweet_default_device_create;
    typedef void *(*OrigFn)(void *, SEL, void *);
    return ((OrigFn)g_origVendorInit1)((__bridge void *)self, _cmd, defFn);
}

static id hook_vendorShared(id self, SEL _cmd, void *defFn) {
    Dl_info d1; memset(&d1, 0, sizeof(d1));
    if (defFn) dladdr(defFn, &d1);
    hlog("BWFigCaptureDeviceVendor +sharedWithDef: defFn=%p(%s)", defFn, d1.dli_sname ? d1.dli_sname : "?");
    if (!defFn) defFn = (void *)sweet_default_device_create;
    typedef id (*OrigFn)(id, SEL, void *);
    return ((OrigFn)g_origVendorShared)(self, _cmd, defFn);
}

static IMP g_origBackingAttrs = NULL;

static NSDictionary *hook_backingAttrs(id self, SEL _cmd) {
    typedef NSDictionary *(*OrigFn)(id, SEL);
    NSDictionary *attrs = ((OrigFn)g_origBackingAttrs)(self, _cmd);
    if (![attrs isKindOfClass:[NSDictionary class]]) return attrs;
    NSString *uid = attrs[@"UniqueID"];
    if (![uid isKindOfClass:[NSString class]]) return attrs;
    BOOL isBack  = [uid isEqualToString:@"11111111-2222-3333-4444-555555555512"];
    BOOL isFront = [uid isEqualToString:@"11111111-2222-3333-4444-555555555511"];
    if (isBack || isFront) {
        static NSDictionary *g_backAttrs = nil;
        static NSDictionary *g_frontAttrs = nil;
        if (isBack && !g_backAttrs) {
            for (NSString *k in [attrs.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
                if ([k isEqualToString:@"AVCaptureSessionPresetCompressionSettings"]) continue;
                hlog("  BACK attr[%s] = %.120s", k.UTF8String, [[attrs[k] description] UTF8String]);
            }
            NSMutableDictionary *m = [attrs mutableCopy];
            m[@"DeviceType"] = @(2); /* BuiltInWideAngleCamera */
            m[@"Position"] = @(1);   /* Back */
            m[@"LocalizedName"] = @"Back Camera";
            m[@"NonLocalizedName"] = @"Back Camera";
            g_backAttrs = [m copy];
            hlog("Hooked BACK Backing attributes -> DeviceType=2 Position=1");
        }
        if (isFront && !g_frontAttrs) {
            NSMutableDictionary *m = [attrs mutableCopy];
            m[@"DeviceType"] = @(2); /* BuiltInWideAngleCamera */
            m[@"Position"] = @(2);   /* Front */
            m[@"LocalizedName"] = @"Front Camera";
            m[@"NonLocalizedName"] = @"Front Camera";
            g_frontAttrs = [m copy];
            hlog("Hooked FRONT Backing attributes -> DeviceType=2 Position=2");
        }
        return isBack ? g_backAttrs : g_frontAttrs;
    }
    return attrs;
}

static id hook_sourceBackings(id self, SEL _cmd) {
    static int sbCnt = 0;
    if (++sbCnt <= 5 || (sbCnt % 500) == 0) hlog("sourceBackings call #%d", sbCnt);
    typedef id (*OrigFn)(id, SEL);
    id r = ((OrigFn)g_origBackings)(self, _cmd);
    if (![r isKindOfClass:[NSArray class]]) return r;
    NSMutableArray *filtered = [NSMutableArray array];
    for (id b in (NSArray *)r) {
        NSArray *fmts = [b performSelector:@selector(formats)];
        if (fmts.count > 0) [filtered addObject:b];
    }
    return filtered.count > 0 ? filtered : r;
}

static NSArray *hook_discoveryDevices(id self, SEL _cmd) {
    ensure_sweet_devices();
    typedef NSArray *(*OrigFn)(id, SEL);
    NSArray *orig = g_origDiscoveryDevices ? ((OrigFn)g_origDiscoveryDevices)(self, _cmd) : @[];
    NSMutableArray *all = [NSMutableArray arrayWithArray:orig ?: @[]];
    [all addObjectsFromArray:g_sweetDevices];
    hlog("CMIOExtensionDiscoverySession devices -> returning %lu devices", (unsigned long)all.count);
    return all;
}

static IMP g_origStreamStart = NULL;
static IMP g_origStreamSetProp = NULL;
static IMP g_origDevSetProp = NULL;

static int hook_streamStart(id self, SEL _cmd) {
    typedef int (*OrigFn)(id, SEL);
    int rc = ((OrigFn)g_origStreamStart)(self, _cmd);
    hlog("BWFigCaptureStream(%p) start -> %d", self, rc);
    return rc;
}

static int hook_streamSetProp(id self, SEL _cmd, CFStringRef prop, id val) {
    typedef int (*OrigFn)(id, SEL, CFStringRef, id);
    int rc = ((OrigFn)g_origStreamSetProp)(self, _cmd, prop, val);
    if (rc == -12780 && prop && [(__bridge NSString *)prop isEqualToString:@"VideoOutputHandlers"] &&
        [val isKindOfClass:[NSDictionary class]]) {
        NSDictionary *d = (NSDictionary *)val;
        hlog("VideoOutputHandlers keys: %s", [[d.allKeys description] UTF8String]);
        /* Try removing Depth/PointCloud first */
        NSMutableDictionary *clean = [d mutableCopy];
        [clean removeObjectForKey:@"Depth"];
        [clean removeObjectForKey:@"PointCloud"];
        rc = ((OrigFn)g_origStreamSetProp)(self, _cmd, prop, clean);
        hlog("  -> retry VideoOutputHandlers(%s) -> %d", [[clean.allKeys description] UTF8String], rc);
        if (rc == -12787 && prop && [(__bridge NSString *)prop isEqualToString:@"MultipleOutputSupportEnabled"]) {
        hlog("BWFigCaptureStream setProperty:MultipleOutputSupportEnabled -> faking 0");
        return 0;
    }
    if (rc != 0) {
            for (NSString *k in d.allKeys) {
                int r2 = ((OrigFn)g_origStreamSetProp)(self, _cmd, prop, @{ k: d[k] });
                hlog("  -> single key %s -> %d", k.UTF8String, r2);
                if (r2 == 0) { rc = 0; break; }
            }
        }
        return rc;
    }
    if (rc == -12787 && prop && [(__bridge NSString *)prop isEqualToString:@"MultipleOutputSupportEnabled"]) {
        hlog("BWFigCaptureStream setProperty:MultipleOutputSupportEnabled -> faking 0");
        return 0;
    }
    if (rc != 0) {
        hlog("BWFigCaptureStream setProperty:%s val=%.80s -> %d",
             prop ? [(__bridge NSString *)prop UTF8String] : "nil",
             val ? [[val description] UTF8String] : "nil", rc);
    }
    return rc;
}

static int hook_devSetProp(id self, SEL _cmd, CFStringRef prop, id val) {
    typedef int (*OrigFn)(id, SEL, CFStringRef, id);
    int rc = ((OrigFn)g_origDevSetProp)(self, _cmd, prop, val);
    if (rc == -12787 && prop && [(__bridge NSString *)prop isEqualToString:@"MultipleOutputSupportEnabled"]) {
        hlog("BWFigCaptureStream setProperty:MultipleOutputSupportEnabled -> faking 0");
        return 0;
    }
    if (rc != 0) {
        hlog("BWFigCaptureDevice setProperty:%s val=%.80s -> %d",
             prop ? [(__bridge NSString *)prop UTF8String] : "nil",
             val ? [[val description] UTF8String] : "nil", rc);
    }
    return rc;
}

/* ---- Software Pixel Transfer (replaces AppleM2Scaler / VTPixelTransferSession -16401) ---- */
static CVPixelBufferRef sw_transfer_pixel_buffer(CVPixelBufferRef src,
                                                 size_t dstW, size_t dstH, OSType dstPF,
                                                 int rotDeg, BOOL flipH, BOOL flipV,
                                                 id pixelBufferPool) {
    if (!src) return NULL;
    OSType srcPF = CVPixelBufferGetPixelFormatType(src);
    size_t srcW  = CVPixelBufferGetWidth(src);
    size_t srcH  = CVPixelBufferGetHeight(src);
    if (dstW == 0) dstW = (rotDeg == 90 || rotDeg == 270) ? srcH : srcW;
    if (dstH == 0) dstH = (rotDeg == 90 || rotDeg == 270) ? srcW : srcH;
    if (dstPF == 0) dstPF = srcPF;

    BOOL srcIsNV12 = (srcPF == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                      srcPF == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    BOOL dstIsNV12 = (dstPF == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                      dstPF == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    BOOL dstIsBGRA = (dstPF == kCVPixelFormatType_32BGRA);

    if (!srcIsNV12 || (!dstIsNV12 && !dstIsBGRA)) {
        return NULL;
    }

    CVPixelBufferRef dst = NULL;
    if (pixelBufferPool) {
        typedef CVPixelBufferRef (*NewBufFn)(id, SEL);
        if ([pixelBufferPool respondsToSelector:sel_registerName("newPixelBuffer")]) {
            dst = ((NewBufFn)objc_msgSend)(pixelBufferPool, sel_registerName("newPixelBuffer"));
            if (dst && (CVPixelBufferGetWidth(dst) != dstW || CVPixelBufferGetHeight(dst) != dstH ||
                        CVPixelBufferGetPixelFormatType(dst) != dstPF)) {
                CVPixelBufferRelease(dst);
                dst = NULL;
            }
        }
    }
    if (!dst) {
        NSDictionary *attrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        if (CVPixelBufferCreate(kCFAllocatorDefault, dstW, dstH, dstPF,
                                (__bridge CFDictionaryRef)attrs, &dst) != kCVReturnSuccess || !dst)
            return NULL;
    }

    CVBufferPropagateAttachments(src, dst);
    if (dstIsNV12) {
        CVBufferSetAttachment(dst, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(dst, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(dst, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    }

    CVPixelBufferLockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(dst, 0);

    const uint8_t *sY   = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src, 0);
    size_t         sYSt = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
    const uint8_t *sUV  = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src, 1);
    size_t         sUVSt= CVPixelBufferGetBytesPerRowOfPlane(src, 1);

    int rot = ((rotDeg % 360) + 360) % 360;

    if (dstIsNV12) {
        uint8_t *dY    = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst, 0);
        size_t   dYSt  = CVPixelBufferGetBytesPerRowOfPlane(dst, 0);
        uint8_t *dUV   = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst, 1);
        size_t   dUVSt = CVPixelBufferGetBytesPerRowOfPlane(dst, 1);

        if (rot == 0 && !flipH && !flipV && srcW == dstW && srcH == dstH) {
            for (size_t y = 0; y < dstH; y++)
                memcpy(dY + y * dYSt, sY + y * sYSt, dstW);
            for (size_t y = 0; y < dstH / 2; y++)
                memcpy(dUV + y * dUVSt, sUV + y * sUVSt, dstW);
        } else {
            for (size_t dy = 0; dy < dstH; dy++) {
                uint8_t *dyr  = dY + dy * dYSt;
                uint8_t *duvr = ((dy & 1) == 0) ? (dUV + (dy >> 1) * dUVSt) : NULL;
                size_t uy = flipV ? (dstH - 1 - dy) : dy;
                for (size_t dx = 0; dx < dstW; dx++) {
                    size_t ux = flipH ? (dstW - 1 - dx) : dx;
                    size_t sx, sy;
                    if (rot == 90) {
                        sx = (uy * srcW) / dstH;
                        sy = srcH - 1 - (ux * srcH) / dstW;
                    } else if (rot == 180) {
                        sx = srcW - 1 - (ux * srcW) / dstW;
                        sy = srcH - 1 - (uy * srcH) / dstH;
                    } else if (rot == 270) {
                        sx = srcW - 1 - (uy * srcW) / dstH;
                        sy = (ux * srcH) / dstW;
                    } else {
                        sx = (ux * srcW) / dstW;
                        sy = (uy * srcH) / dstH;
                    }
                    if (sx >= srcW) sx = srcW - 1;
                    if (sy >= srcH) sy = srcH - 1;
                    dyr[dx] = sY[sy * sYSt + sx];
                    if (duvr && (dx & 1) == 0) {
                        const uint8_t *uvp = sUV + (sy >> 1) * sUVSt + (sx & ~1ul);
                        duvr[dx]     = uvp[0];
                        duvr[dx + 1] = uvp[1];
                    }
                }
            }
        }
    } else if (dstIsBGRA) {
        uint8_t *dBase = (uint8_t *)CVPixelBufferGetBaseAddress(dst);
        size_t   dStr  = CVPixelBufferGetBytesPerRow(dst);
        for (size_t dy = 0; dy < dstH; dy++) {
            uint8_t *dr = dBase + dy * dStr;
            size_t uy = flipV ? (dstH - 1 - dy) : dy;
            for (size_t dx = 0; dx < dstW; dx++) {
                size_t ux = flipH ? (dstW - 1 - dx) : dx;
                size_t sx, sy;
                if (rot == 90) {
                    sx = (uy * srcW) / dstH;
                    sy = srcH - 1 - (ux * srcH) / dstW;
                } else if (rot == 180) {
                    sx = srcW - 1 - (ux * srcW) / dstW;
                    sy = srcH - 1 - (uy * srcH) / dstH;
                } else if (rot == 270) {
                    sx = srcW - 1 - (uy * srcW) / dstH;
                    sy = (ux * srcH) / dstW;
                } else {
                    sx = (ux * srcW) / dstW;
                    sy = (uy * srcH) / dstH;
                }
                if (sx >= srcW) sx = srcW - 1;
                if (sy >= srcH) sy = srcH - 1;
                int C = (int)sY[sy * sYSt + sx] - 16;
                const uint8_t *uvp = sUV + (sy >> 1) * sUVSt + (sx & ~1ul);
                int D = (int)uvp[0] - 128;
                int E = (int)uvp[1] - 128;
                int r = (298 * C + 409 * E + 128) >> 8;
                int g = (298 * C - 100 * D - 208 * E + 128) >> 8;
                int b = (298 * C + 516 * D + 128) >> 8;
                dr[dx*4 + 0] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
                dr[dx*4 + 1] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
                dr[dx*4 + 2] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
                dr[dx*4 + 3] = 255;
            }
        }
    }

    CVPixelBufferUnlockBaseAddress(dst, 0);
    CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
    return dst;
}

static IMP g_origPTPrep = NULL;
static IMP g_origPTRender = NULL;
static IMP g_origPTSelect = NULL;
static IMP g_origPTLive = NULL;
static int g_ptRenderCount = 0;

static void hook_ptPrep(id self, SEL _cmd) {
    typedef unsigned long (*ULFn)(id, SEL);
    typedef unsigned int (*UIFn)(id, SEL);
    typedef int (*IFn)(id, SEL);
    unsigned long ow = ((ULFn)objc_msgSend)(self, sel_registerName("outputWidth"));
    unsigned long oh = ((ULFn)objc_msgSend)(self, sel_registerName("outputHeight"));
    unsigned int opf = ((UIFn)objc_msgSend)(self, sel_registerName("outputPixelFormat"));
    int rot = ((IFn)objc_msgSend)(self, sel_registerName("rotationDegrees"));
    hlog("BWPixelTransferNode(%p) prep: out=%lux%lu fmt=0x%08x rot=%d", self, ow, oh, opf, rot);
    typedef void (*OrigFn)(id, SEL);
    if (g_origPTPrep) ((OrigFn)g_origPTPrep)(self, _cmd);
}

static void hook_ptSelect(id self, SEL _cmd, id fmt, id input) {
    hlog("BWPixelTransferNode(%p) didSelectFormat: %s", self, fmt ? [[fmt description] UTF8String] : "nil");
    typedef void (*OrigFn)(id, SEL, id, id);
    if (g_origPTSelect) ((OrigFn)g_origPTSelect)(self, _cmd, fmt, input);
}

static void hook_ptLive(id self, SEL _cmd, int64_t cid, id fmt, id input) {
    hlog("BWPixelTransferNode(%p) didBecomeLive cid=%lld fmt=%s", self, cid, fmt ? [[fmt description] UTF8String] : "nil");
    typedef void (*OrigFn)(id, SEL, int64_t, id, id);
    if (g_origPTLive) ((OrigFn)g_origPTLive)(self, _cmd, cid, fmt, input);
}

static void hook_ptRender(id self, SEL _cmd, CMSampleBufferRef sb, id input) {
    typedef id (*IdFn)(id, SEL);
    typedef unsigned long (*ULFn)(id, SEL);
    typedef unsigned int (*UIFn)(id, SEL);
    typedef int (*IFn)(id, SEL);
    typedef BOOL (*BFn)(id, SEL);
    typedef void (*EmitFn)(id, SEL, CMSampleBufferRef);

    id outNode = ((IdFn)objc_msgSend)(self, sel_registerName("output"));
    CVPixelBufferRef srcPB = sb ? CMSampleBufferGetImageBuffer(sb) : NULL;
    if (!outNode || !srcPB) {
        typedef void (*OrigFn)(id, SEL, CMSampleBufferRef, id);
        if (g_origPTRender) ((OrigFn)g_origPTRender)(self, _cmd, sb, input);
        return;
    }

    id vfmt = ((IdFn)objc_msgSend)(outNode, sel_registerName("videoFormat"));
    if (!vfmt) vfmt = ((IdFn)objc_msgSend)(outNode, sel_registerName("liveFormat"));
    size_t outW = vfmt ? (size_t)((ULFn)objc_msgSend)(vfmt, sel_registerName("width")) : (size_t)((ULFn)objc_msgSend)(self, sel_registerName("outputWidth"));
    size_t outH = vfmt ? (size_t)((ULFn)objc_msgSend)(vfmt, sel_registerName("height")) : (size_t)((ULFn)objc_msgSend)(self, sel_registerName("outputHeight"));
    OSType outPF = vfmt ? (OSType)((UIFn)objc_msgSend)(vfmt, sel_registerName("pixelFormat")) : (OSType)((UIFn)objc_msgSend)(self, sel_registerName("outputPixelFormat"));
    int rot = ((IFn)objc_msgSend)(self, sel_registerName("rotationDegrees"));
    BOOL flipH = ((BFn)objc_msgSend)(self, sel_registerName("flipHorizontal"));
    BOOL flipV = ((BFn)objc_msgSend)(self, sel_registerName("flipVertical"));

    size_t srcW = CVPixelBufferGetWidth(srcPB);
    size_t srcH = CVPixelBufferGetHeight(srcPB);
    OSType srcPF = CVPixelBufferGetPixelFormatType(srcPB);

    if (++g_ptRenderCount <= 5 || (g_ptRenderCount % 100) == 0) {
        hlog("BWPixelTransferNode(%p) render #%d: src=%zux%zu(0x%08x) -> dst=%zux%zu(0x%08x) rot=%d fH=%d fV=%d",
             self, g_ptRenderCount, srcW, srcH, (unsigned)srcPF, outW, outH, (unsigned)outPF, rot, flipH, flipV);
    }

    if ((outW == 0 || outW == srcW) && (outH == 0 || outH == srcH) &&
        (outPF == 0 || outPF == srcPF) && rot == 0 && !flipH && !flipV) {
        ((EmitFn)objc_msgSend)(outNode, sel_registerName("emitSampleBuffer:"), sb);
        return;
    }

    id pool = ((IdFn)objc_msgSend)(outNode, sel_registerName("livePixelBufferPool"));
    CVPixelBufferRef dstPB = sw_transfer_pixel_buffer(srcPB, outW, outH, outPF, rot, flipH, flipV, pool);
    if (!dstPB) {
        ((EmitFn)objc_msgSend)(outNode, sel_registerName("emitSampleBuffer:"), sb);
        return;
    }

    CMVideoFormatDescriptionRef fdesc = NULL;
    CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, dstPB, &fdesc);
    CMSampleTimingInfo ti;
    memset(&ti, 0, sizeof(ti));
    ti.duration = CMSampleBufferGetDuration(sb);
    ti.presentationTimeStamp = CMSampleBufferGetPresentationTimeStamp(sb);
    ti.decodeTimeStamp = kCMTimeInvalid;
    CMSampleBufferRef outSB = NULL;
    if (fdesc) {
        CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, dstPB, true, NULL, NULL, fdesc, &ti, &outSB);
        CFRelease(fdesc);
    }
    CVPixelBufferRelease(dstPB);
    if (outSB) {
        CMPropagateAttachments(sb, outSB);
        ((EmitFn)objc_msgSend)(outNode, sel_registerName("emitSampleBuffer:"), outSB);
        CFRelease(outSB);
    }
}

static IMP g_origGraphStart = NULL;
static IMP g_origGraphCommit = NULL;
static IMP g_origGraphAddNode = NULL;

static BOOL hook_graphAddNode(id self, SEL _cmd, id node, NSError **errOut) {
    typedef BOOL (*OrigFn)(id, SEL, id, NSError **);
    BOOL ok = ((OrigFn)g_origGraphAddNode)(self, _cmd, node, errOut);
    hlog("BWGraph(%p) addNode: %s(%p) -> ok=%d",
         self, node ? object_getClassName(node) : "nil", node, ok);
    return ok;
}

static BOOL hook_graphStart(id self, SEL _cmd, NSError **errOut) {
    typedef BOOL (*OrigFn)(id, SEL, NSError **);
    BOOL ok = ((OrigFn)g_origGraphStart)(self, _cmd, errOut);
    typedef int (*ErrFn)(id, SEL);
    int es = ((ErrFn)objc_msgSend)(self, sel_registerName("errorStatus"));
    hlog("BWGraph(%p) start -> ok=%d errStatus=%d err=%s",
         self, ok, es, (errOut && *errOut) ? [[*errOut description] UTF8String] : "nil");
    return ok;
}

static BOOL hook_graphCommit(id self, SEL _cmd, int64_t cid, NSError **errOut) {
    typedef BOOL (*OrigFn)(id, SEL, int64_t, NSError **);
    BOOL ok = ((OrigFn)g_origGraphCommit)(self, _cmd, cid, errOut);
    typedef int (*ErrFn)(id, SEL);
    int es = ((ErrFn)objc_msgSend)(self, sel_registerName("errorStatus"));
    hlog("BWGraph(%p) commit cid=%lld -> ok=%d errStatus=%d err=%s",
         self, cid, ok, es, (errOut && *errOut) ? [[*errOut description] UTF8String] : "nil");
    return ok;
}

static IMP g_origSrcAllocPools = NULL;
static IMP g_origSrcDidSelectFmt = NULL;

static void hook_srcDidSelectFmt(id self, SEL _cmd, id fmt, id output) {
    typedef id (*IdFn)(id, SEL);
    NSString *oname = output ? ((IdFn)objc_msgSend)(output, sel_registerName("name")) : nil;
    hlog("BWMultiStreamCameraSourceNode didSelectFormat:%s forOutput:%s(%p)",
         fmt ? [[fmt description] UTF8String] : "nil",
         oname ? oname.UTF8String : "?", output);
    typedef void (*OrigFn)(id, SEL, id, id);
    if (g_origSrcDidSelectFmt) ((OrigFn)g_origSrcDidSelectFmt)(self, _cmd, fmt, output);
}

static int hook_srcAllocPools(id self, SEL _cmd, id otherSrc) {
    typedef id (*IdFn)(id, SEL);
    typedef unsigned int (*UIFn)(id, SEL);
    typedef unsigned long (*ULFn)(id, SEL);
    NSArray *outs = ((IdFn)objc_msgSend)(self, sel_registerName("outputs"));
    id validFmt = nil;
    for (id o in outs) {
        id vf = ((IdFn)objc_msgSend)(o, sel_registerName("videoFormat"));
        if (vf && ((UIFn)objc_msgSend)(vf, sel_registerName("pixelFormat")) != 0) {
            validFmt = vf;
            break;
        }
    }
    if (!validFmt) {
        /* Build a default 640x480 420v BWVideoFormat if none exists */
        Class reqCls = objc_getClass("BWVideoFormatRequirements");
        Class fmtCls = objc_getClass("BWVideoFormat");
        if (reqCls && fmtCls) {
            id req = [[reqCls alloc] init];
            if ([req respondsToSelector:sel_registerName("setWidth:")])
                ((void (*)(id, SEL, unsigned long))objc_msgSend)(req, sel_registerName("setWidth:"), 640);
            if ([req respondsToSelector:sel_registerName("setHeight:")])
                ((void (*)(id, SEL, unsigned long))objc_msgSend)(req, sel_registerName("setHeight:"), 480);
            if ([req respondsToSelector:sel_registerName("setSupportedPixelFormats:")])
                ((void (*)(id, SEL, id))objc_msgSend)(req, sel_registerName("setSupportedPixelFormats:"), @[@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)]);
            if ([fmtCls respondsToSelector:sel_registerName("formatByResolvingRequirements:")])
                validFmt = ((id (*)(id, SEL, id))objc_msgSend)(fmtCls, sel_registerName("formatByResolvingRequirements:"), @[req]);
            hlog("Synthesized default BWVideoFormat: %s", validFmt ? [[validFmt description] UTF8String] : "nil");
        }
    }
    for (id o in outs) {
        uint32_t mt = ((UIFn)objc_msgSend)(o, sel_registerName("mediaType"));
        if (mt != kCMMediaType_Video) continue;
        NSString *oname = ((IdFn)objc_msgSend)(o, sel_registerName("name"));
        id vf = ((IdFn)objc_msgSend)(o, sel_registerName("videoFormat"));
        id cons = ((IdFn)objc_msgSend)(o, sel_registerName("consumer"));
        unsigned int pf = vf ? ((UIFn)objc_msgSend)(vf, sel_registerName("pixelFormat")) : 0;
        unsigned long w = vf ? ((ULFn)objc_msgSend)(vf, sel_registerName("width")) : 0;
        unsigned long h = vf ? ((ULFn)objc_msgSend)(vf, sel_registerName("height")) : 0;
        hlog("  srcOut %s(%p) cons=%p fmt=%lux%lu(0x%08x)",
             oname ? oname.UTF8String : "?", o, cons, w, h, pf);
        if (pf == 0 && validFmt) {
            hlog("  -> patching missing format on srcOut %s to %s",
                 oname ? oname.UTF8String : "?", [[validFmt description] UTF8String]);
            ((void (*)(id, SEL, id))objc_msgSend)(o, sel_registerName("setFormat:"), validFmt);
        }
    }
    typedef int (*OrigFn)(id, SEL, id);
    return g_origSrcAllocPools ? ((OrigFn)g_origSrcAllocPools)(self, _cmd, otherSrc) : 0;
}

static IMP g_origParsedCfgInit = NULL;
static void *hook_parsedCfgInit(id self, SEL _cmd, id sessCfg, BOOL clientTime, id restr) {
    typedef void *(*OrigFn)(void *, SEL, id, BOOL, id);
    void *r = ((OrigFn)g_origParsedCfgInit)((__bridge void *)self, _cmd, sessCfg, clientTime, restr);
    if (r) {
        id obj = (__bridge id)r;
        typedef id (*IdFn)(id, SEL);
        NSArray *cams = ((IdFn)objc_msgSend)(obj, sel_registerName("parsedCameraSourceConfigurations"));
        NSArray *prevs = ((IdFn)objc_msgSend)(obj, sel_registerName("parsedPreviewSinkConfigurations"));
        NSArray *vids = ((IdFn)objc_msgSend)(obj, sel_registerName("parsedVideoDataSinkConfigurations"));
        NSArray *stills = ((IdFn)objc_msgSend)(obj, sel_registerName("parsedStillImageSinkConfigurations"));
        hlog("ParsedSessionCfg: cams=%lu prevs=%lu vids=%lu stills=%lu | raw=%.1000s",
             (unsigned long)cams.count, (unsigned long)prevs.count,
             (unsigned long)vids.count, (unsigned long)stills.count,
             sessCfg ? [[sessCfg description] UTF8String] : "nil");
    }
    return r;
}

static void dump_ivars(id obj, const char *tag) {
    if (!obj) return;
    for (Class c = object_getClass(obj); c && c != [NSObject class]; c = class_getSuperclass(c)) {
        unsigned int cnt = 0;
        Ivar *ivars = class_copyIvarList(c, &cnt);
        for (unsigned int i = 0; i < cnt; i++) {
            const char *name = ivar_getName(ivars[i]);
            const char *type = ivar_getTypeEncoding(ivars[i]);
            ptrdiff_t off = ivar_getOffset(ivars[i]);
            uint8_t *base = (uint8_t *)(__bridge void *)obj + off;
            if (type && type[0] == '@') {
                id v = object_getIvar(obj, ivars[i]);
                hlog("  %s(%s).%s = %p (%.60s)", tag, class_getName(c), name, (__bridge void *)v, v ? [[v description] UTF8String] : "nil");
            } else if (type && (type[0] == 'B' || type[0] == 'c')) {
                hlog("  %s(%s).%s = %d", tag, class_getName(c), name, (int)(*(int8_t *)base));
            } else if (type && (type[0] == 'i' || type[0] == 'I')) {
                hlog("  %s(%s).%s = %d (0x%x)", tag, class_getName(c), name, *(int *)base, *(unsigned int *)base);
            }
        }
        free(ivars);
    }
}

static void dump_func_calls(const char *tag, void *fn, int n_insns) {
    uint32_t *p = (uint32_t *)fn;
    hlog("=== dump_func_calls %s @ %p ===", tag, fn);
    for (int i = 0; i < n_insns; i++) {
        uint32_t insn = p[i];
        if ((insn & 0xFC000000u) == 0x94000000u) {
            int32_t imm = (int32_t)(insn & 0x03FFFFFFu);
            if (imm & 0x02000000) imm |= (int32_t)0xFC000000u;
            uintptr_t tgt = (uintptr_t)&p[i] + ((intptr_t)imm << 2);
            Dl_info di; memset(&di, 0, sizeof(di));
            dladdr((void *)tgt, &di);
            hlog("  +%03x BL 0x%lx (%s)", i*4, (unsigned long)tgt, di.dli_sname ? di.dli_sname : "?");
        }
    }
}

static IMP g_origPipeAddNode = NULL;
static BOOL hook_pipeAddNode(id self, SEL _cmd, id node, NSError **errOut) {
    typedef BOOL (*OrigFn)(id, SEL, id, NSError **);
    BOOL ok = ((OrigFn)g_origPipeAddNode)(self, _cmd, node, errOut);
    hlog("FigCapturePipeline(%s %p) addNode:%s -> ok=%d err=%s",
         object_getClassName(self), self, node ? object_getClassName(node) : "nil",
         ok, (errOut && *errOut) ? [[*errOut description] UTF8String] : "nil");
    return ok;
}

static IMP g_origPrevPipeInit = NULL;
static void *hook_prevPipeInit(id self, SEL _cmd, id cfg, id srcOut, id imgQ, id graph, id name, id infSched, id capDev, id tapDel, id zoomDel, id stillOuts) {
    NSString *srcName = srcOut ? ((id (*)(id, SEL))objc_msgSend)(srcOut, sel_registerName("name")) : nil;
    hlog("FigCapturePreviewSinkPipeline init ENTER: self=%s cfg=%p srcOut=%p(%s) imgQ=%p graph=%p capDev=%p name=%s",
         object_getClassName(self), cfg, srcOut, srcName ? srcName.UTF8String : "?", imgQ, graph, capDev, name ? [[name description] UTF8String] : "nil");
    if (cfg && !imgQ) {
        Ivar ivSink = class_getInstanceVariable(object_getClass(cfg), "_sinkID");
        id sinkID = ivSink ? object_getIvar(cfg, ivSink) : nil;
        Ivar ivTok = class_getInstanceVariable(object_getClass(cfg), "_clientAuditToken");
        Ivar ivRem = class_getInstanceVariable(object_getClass(cfg), "_remoteVideoPreview");
        if (ivRem) *(uint8_t *)((uint8_t *)(__bridge void *)cfg + ivar_getOffset(ivRem)) = 0;

        Class iqCls = objc_getClass("BWImageQueueSinkNode");
        if (iqCls && sinkID && ivTok) {
            audit_token_t tok;
            memcpy(&tok, (uint8_t *)(__bridge void *)cfg + ivar_getOffset(ivTok), sizeof(tok));
            typedef id (*IQInitFn)(id, SEL, BOOL, BOOL, audit_token_t, id);
            id newIQ = ((IQInitFn)objc_msgSend)([iqCls alloc],
                sel_registerName("initWithHFRSupport:ispJitterCompensationEnabled:clientAuditToken:sinkID:"),
                NO, NO, tok, sinkID);
            hlog("  synthesized BWImageQueueSinkNode=%p for sinkID=%s (pid=%d)",
                 newIQ, [[sinkID description] UTF8String], (int)tok.val[5]);
            if (newIQ) imgQ = newIQ;
        }
    }
    typedef void *(*OrigFn)(void *, SEL, id, id, id, id, id, id, id, id, id, id);
    void *r = ((OrigFn)g_origPrevPipeInit)((__bridge void *)self, _cmd, cfg, srcOut, imgQ, graph, name, infSched, capDev, tapDel, zoomDel, stillOuts);
    if (r) {
        id obj = (__bridge id)r;
        typedef id (*IdFn)(id, SEL);
        id iq = ((IdFn)objc_msgSend)(obj, sel_registerName("imageQueueSinkNode"));
        id sc = ((IdFn)objc_msgSend)(obj, sel_registerName("scalerNode"));
        id fl = ((IdFn)objc_msgSend)(obj, sel_registerName("filterNode"));
        NSArray *ns = ((IdFn)objc_msgSend)(obj, sel_registerName("nodes"));
        hlog("FigCapturePreviewSinkPipeline init EXIT -> %p iq=%p sc=%p fl=%p nodes=%lu",
             r, iq, sc, fl, (unsigned long)ns.count);
        if (iq && ns.count == 0 && srcOut && graph) {
            Class ptCls = objc_getClass("BWPixelTransferNode");
            id pt = ptCls ? [[ptCls alloc] init] : nil;
            int rot = 90;
            BOOL flipH = NO;
            unsigned long outW = 480, outH = 640;
            if (cfg) {
                Ivar ivConn = class_getInstanceVariable(object_getClass(cfg), "_videoPreviewSinkConnectionConfiguration");
                id conn = ivConn ? object_getIvar(cfg, ivConn) : nil;
                if (conn) {
                    Ivar ivR = class_getInstanceVariable(object_getClass(conn), "_rotationDegrees");
                    Ivar ivM = class_getInstanceVariable(object_getClass(conn), "_mirroringEnabled");
                    Ivar ivW = class_getInstanceVariable(object_getClass(conn), "_outputWidth");
                    Ivar ivH = class_getInstanceVariable(object_getClass(conn), "_outputHeight");
                    if (ivR) rot = *(int *)((uint8_t *)(__bridge void *)conn + ivar_getOffset(ivR));
                    if (ivM) flipH = *(uint8_t *)((uint8_t *)(__bridge void *)conn + ivar_getOffset(ivM)) != 0;
                    if (ivW) { int w = *(int *)((uint8_t *)(__bridge void *)conn + ivar_getOffset(ivW)); if (w > 0) outW = (unsigned long)w; }
                    if (ivH) { int h = *(int *)((uint8_t *)(__bridge void *)conn + ivar_getOffset(ivH)); if (h > 0) outH = (unsigned long)h; }
                }
            }
            /* Keep native landscape 640x480 (0 deg); sweet-camd already mirrors front cam */
            outW = 640;
            outH = 480;
            rot = 0;
            if (pt) {
                ((void (*)(id, SEL, unsigned long))objc_msgSend)(pt, sel_registerName("setOutputWidth:"), outW);
                ((void (*)(id, SEL, unsigned long))objc_msgSend)(pt, sel_registerName("setOutputHeight:"), outH);
                ((void (*)(id, SEL, unsigned int))objc_msgSend)(pt, sel_registerName("setOutputPixelFormat:"), kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
                ((void (*)(id, SEL, int))objc_msgSend)(pt, sel_registerName("setRotationDegrees:"), 0);
                ((void (*)(id, SEL, BOOL))objc_msgSend)(pt, sel_registerName("setFlipHorizontal:"), NO);
                ((void (*)(id, SEL, BOOL))objc_msgSend)(pt, sel_registerName("setFlipVertical:"), NO);
                ((void (*)(id, SEL, BOOL))objc_msgSend)(pt, sel_registerName("setPassesBuffersThroughWhenPossible:"), YES);
            }
            NSError *aerr = nil;
            typedef BOOL (*AddNodeFn)(id, SEL, id, NSError **);
            typedef BOOL (*ConnFn)(id, SEL, id, id, id);
            BOOL ok1 = pt ? ((AddNodeFn)objc_msgSend)(obj, sel_registerName("addNode:error:"), pt, &aerr) : NO;
            BOOL ok2 = ((AddNodeFn)objc_msgSend)(obj, sel_registerName("addNode:error:"), iq, &aerr);
            BOOL c1 = NO, c2 = NO;
            if (ok1 && ok2) {
                id ptIn  = ((IdFn)objc_msgSend)(pt, sel_registerName("input"));
                id ptOut = ((IdFn)objc_msgSend)(pt, sel_registerName("output"));
                id iqIn  = ((IdFn)objc_msgSend)(iq, sel_registerName("input"));
                c1 = ((ConnFn)objc_msgSend)(graph, sel_registerName("connectOutput:toInput:pipelineStage:"), srcOut, ptIn, nil);
                c2 = ((ConnFn)objc_msgSend)(graph, sel_registerName("connectOutput:toInput:pipelineStage:"), ptOut, iqIn, nil);
            }
            uint32_t slot = ((uint32_t (*)(id, SEL))objc_msgSend)(iq, sel_registerName("imageQueueSlot"));
            hlog("  WIRED PreviewPipeline: pt=%p(%lux%lu rot=%d flipH=%d) add=(%d,%d) conn=(%d,%d) slot=0x%x",
                 pt, outW, outH, rot, flipH, ok1, ok2, c1, c2, slot);
        }
    } else {
        hlog("FigCapturePreviewSinkPipeline init EXIT -> NULL!");
    }
    return r;
}

static IMP g_origImgQInit = NULL;
static void *hook_imgQInit(id self, SEL _cmd, BOOL hfr, BOOL jitter, audit_token_t tok, id sinkID) {
    typedef void *(*OrigFn)(void *, SEL, BOOL, BOOL, audit_token_t, id);
    void *r = ((OrigFn)g_origImgQInit)((__bridge void *)self, _cmd, hfr, jitter, tok, sinkID);
    hlog("BWImageQueueSinkNode init(hfr=%d jitter=%d sinkID=%s) -> %p",
         hfr, jitter, sinkID ? [[sinkID description] UTF8String] : "nil", r);
    return r;
}

static IMP g_origIQPayload = NULL;
static id hook_iqPayload(id self, SEL _cmd) {
    typedef id (*OrigFn)(id, SEL);
    id r = g_origIQPayload ? ((OrigFn)g_origIQPayload)(self, _cmd) : nil;
    if (!r) {
        id iq = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("imageQueueSinkNode"));
        uint32_t slot = iq ? ((uint32_t (*)(id, SEL))objc_msgSend)(iq, sel_registerName("imageQueueSlot")) : 0;
        id sinkID = [self respondsToSelector:sel_registerName("sinkID")]
            ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("sinkID")) : nil;
        if (slot != 0) {
            NSMutableDictionary *d = [NSMutableDictionary dictionary];
            d[@"ImageQueueSlot"] = @(slot);
            d[@"ImageQueueWidth"] = @(640);
            d[@"ImageQueueHeight"] = @(480);
            d[@"ImageQueueRotationDegrees"] = @(90);
            if (sinkID) d[@"SectionID"] = sinkID;
            r = [d copy];
        }
    }
    hlog("PreviewSinkPipeline(%p) imageQueueUpdatedPayload -> %s", self, r ? [[r description] UTF8String] : "nil");
    return r;
}

static IMP g_origIQEnq = NULL;
static void hook_iqEnq(id self, SEL _cmd, id node, CMSampleBufferRef sb, BOOL ok) {
    static int ec = 0;
    if (++ec <= 5 || (ec % 100) == 0)
        hlog("BWFigCaptureSession didAttemptToEnqueue #%d: node=%p ok=%d", ec, node, ok);
    typedef void (*OrigFn)(id, SEL, id, CMSampleBufferRef, BOOL);
    if (g_origIQEnq) ((OrigFn)g_origIQEnq)(self, _cmd, node, sb, ok);
}

static IMP g_origImgQRender = NULL;
static int g_imgQCount = 0;

static void hook_imgQRender(id self, SEL _cmd, CMSampleBufferRef sb, id input) {
    if (++g_imgQCount <= 5 || (g_imgQCount % 100) == 0) {
        CVImageBufferRef ib = sb ? CMSampleBufferGetImageBuffer(sb) : NULL;
        OSType pf = ib ? CVPixelBufferGetPixelFormatType(ib) : 0;
        size_t w = ib ? CVPixelBufferGetWidth(ib) : 0;
        size_t h = ib ? CVPixelBufferGetHeight(ib) : 0;
        CMTime pts = sb ? CMSampleBufferGetPresentationTimeStamp(sb) : kCMTimeInvalid;
        hlog("BWImageQueueSinkNode render #%d: %zux%zu fmt=0x%08x pts=%.3f",
             g_imgQCount, w, h, (unsigned)pf, CMTimeGetSeconds(pts));
    }
    typedef void (*OrigFn)(id, SEL, CMSampleBufferRef, id);
    if (g_origImgQRender) ((OrigFn)g_origImgQRender)(self, _cmd, sb, input);
}

static IMP g_origPrevPipeSetRunning = NULL;
static void hook_prevPipeSetRunning(id self, SEL _cmd, BOOL r) {
    hlog("FigCaptureSessionPreviewSinkPipeline(%p) setPreviewRunning:%d", self, r);
    typedef void (*OrigFn)(id, SEL, BOOL);
    if (g_origPrevPipeSetRunning) ((OrigFn)g_origPrevPipeSetRunning)(self, _cmd, r);
}

static IMP g_origImgQPrep = NULL;
static void hook_imgQPrep(id self, SEL _cmd) {
    hlog("BWImageQueueSinkNode prepareForCurrentConfigurationToBecomeLive self=%p", self);
    typedef void (*OrigFn)(id, SEL);
    if (g_origImgQPrep) ((OrigFn)g_origImgQPrep)(self, _cmd);
}

static IMP g_origImgQDrop = NULL;
static IMP g_origImgQLive = NULL;
static int g_imgQDropCnt = 0;

static void hook_imgQDrop(id self, SEL _cmd, id dropped, id input) {
    if (++g_imgQDropCnt <= 5)
        hlog("BWImageQueueSinkNode DROPPED #%d: %s", g_imgQDropCnt, [[dropped description] UTF8String]);
    typedef void (*OrigFn)(id, SEL, id, id);
    if (g_origImgQDrop) ((OrigFn)g_origImgQDrop)(self, _cmd, dropped, input);
}

static void hook_imgQLive(id self, SEL _cmd, int64_t cid, id fmt, id input) {
    hlog("BWImageQueueSinkNode didBecomeLive cid=%lld fmt=%s", cid, [[fmt description] UTF8String]);
    typedef void (*OrigFn)(id, SEL, int64_t, id, id);
    if (g_origImgQLive) ((OrigFn)g_origImgQLive)(self, _cmd, cid, fmt, input);
}

static IMP g_origExcInit = NULL;
static void *hook_excInit(id self, SEL _cmd, NSString *name, NSString *reason, NSDictionary *info) {
    hlog("NSException CREATED: %s — %s", name ? name.UTF8String : "?", reason ? reason.UTF8String : "?");
    typedef void *(*OrigFn)(void *, SEL, NSString *, NSString *, NSDictionary *);
    return ((OrigFn)g_origExcInit)((__bridge void *)self, _cmd, name, reason, info);
}

static void sweet_uncaught_exc(NSException *ex) {
    hlog("UNCAUGHT EXCEPTION: %s — %s\n%s",
         ex.name.UTF8String, ex.reason.UTF8String, [[ex.callStackSymbols description] UTF8String]);
}

static id sweet_nsnumber_objectForKey(id self, SEL _cmd, id key) {
    (void)self; (void)_cmd; (void)key;
    return nil;
}

__attribute__((constructor))
static void sweet_cam_hook_init(void) {
    /* Fix VideoToolbox FigGetAlignmentForIOSurfaceOutputToDisplayService calling objectForKey: on NSNumber from IOMFB */
    class_addMethod([NSNumber class], @selector(objectForKey:), (IMP)sweet_nsnumber_objectForKey, "@@:@");
    NSSetUncaughtExceptionHandler(sweet_uncaught_exc);
    Method me = class_getInstanceMethod([NSException class], @selector(initWithName:reason:userInfo:));
    if (me) g_origExcInit = method_setImplementation(me, (IMP)hook_excInit);
    hlog("=== sweet_cam_hook loaded in pid=%d uid=%d ===", getpid(), getuid());
    dlopen("/System/Library/Frameworks/CoreMediaIO.framework/CoreMediaIO", RTLD_NOW);
    dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_NOW);

    Class vCls = objc_getClass("BWFigCaptureDeviceVendor");
    if (vCls) {
        Method m = class_getInstanceMethod(vCls, sel_registerName("initWithDefaultDeviceCreateFunction:cmioExtensionDeviceCreateFunction:cmioDiscoverySession:"));
        if (m) { g_origVendorInit = method_setImplementation(m, (IMP)hook_vendorInit); hlog("Hooked vendor init3"); }
        Method m1 = class_getInstanceMethod(vCls, sel_registerName("initWithDefaultDeviceCreateFunction:"));
        if (m1) { g_origVendorInit1 = method_setImplementation(m1, (IMP)hook_vendorInit1); hlog("Hooked vendor init1"); }
        Method ms = class_getClassMethod(vCls, sel_registerName("sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:"));
        if (ms) { g_origVendorShared = method_setImplementation(ms, (IMP)hook_vendorShared); hlog("Hooked vendor +shared"); }
        Method mc1 = class_getInstanceMethod(vCls, sel_registerName("copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:"));
        if (mc1) { g_origCopyDevForClient = method_setImplementation(mc1, (IMP)hook_copyDevForClient); hlog("Hooked copyDeviceForClient"); }
        Method mc2 = class_getInstanceMethod(vCls, sel_registerName("copyDeviceWithID:forClient:informClientWhenDeviceAvailableAgain:error:"));
        if (mc2) { g_origCopyDevWithID = method_setImplementation(mc2, (IMP)hook_copyDevWithID); hlog("Hooked copyDeviceWithID"); }
        Method ms1 = class_getInstanceMethod(vCls, sel_registerName("copyStreamFromDevice:position:deviceType:deviceClientPriority:allowsStreamControlLoss:error:"));
        if (ms1) { g_origCopyStreamFromDev = method_setImplementation(ms1, (IMP)hook_copyStreamFromDev); hlog("Hooked copyStreamFromDevice"); }
        Method ms2 = class_getInstanceMethod(vCls, sel_registerName("copyStreamsFromDevice:positions:deviceTypes:deviceClientPriority:allowsStreamControlLoss:error:"));
        if (ms2) { g_origCopyStreamsFromDev = method_setImplementation(ms2, (IMP)hook_copyStreamsFromDev); hlog("Hooked copyStreamsFromDevice"); }
    }
    Class bCls = objc_getClass("FigCaptureSourceBackingsProvider");
    if (bCls) {
        Method mb = class_getInstanceMethod(bCls, sel_registerName("sourceBackings"));
        if (mb) { g_origBackings = method_setImplementation(mb, (IMP)hook_sourceBackings); hlog("Hooked sourceBackings"); }
    }
    Class sbCls = objc_getClass("FigCaptureSourceBacking");
    if (sbCls) {
        Method ma = class_getInstanceMethod(sbCls, sel_registerName("attributes"));
        if (ma) { g_origBackingAttrs = method_setImplementation(ma, (IMP)hook_backingAttrs); hlog("Hooked FigCaptureSourceBacking attributes"); }
    }
    Class dCls = objc_getClass("CMIOExtensionDiscoverySession");
    if (dCls) {
        Method m = class_getInstanceMethod(dCls, sel_registerName("devices"));
        if (m) { g_origDiscoveryDevices = method_setImplementation(m, (IMP)hook_discoveryDevices); hlog("Hooked CMIOExtensionDiscoverySession devices"); }
    }
    Class fsCls = objc_getClass("BWFigCaptureStream");
    if (fsCls) {
        Method m1 = class_getInstanceMethod(fsCls, sel_registerName("start"));
        if (m1) g_origStreamStart = method_setImplementation(m1, (IMP)hook_streamStart);
        Method m2 = class_getInstanceMethod(fsCls, sel_registerName("setProperty:value:"));
        if (m2) g_origStreamSetProp = method_setImplementation(m2, (IMP)hook_streamSetProp);
    }
    Class fdCls = objc_getClass("BWFigCaptureDevice");
    if (fdCls) {
        Method m3 = class_getInstanceMethod(fdCls, sel_registerName("setProperty:value:"));
        if (m3) g_origDevSetProp = method_setImplementation(m3, (IMP)hook_devSetProp);
    }
    Class ptCls = objc_getClass("BWPixelTransferNode");
    if (ptCls) {
        Method mp1 = class_getInstanceMethod(ptCls, sel_registerName("prepareForCurrentConfigurationToBecomeLive"));
        if (mp1) g_origPTPrep = method_setImplementation(mp1, (IMP)hook_ptPrep);
        Method mp2 = class_getInstanceMethod(ptCls, sel_registerName("didSelectFormat:forInput:"));
        if (mp2) g_origPTSelect = method_setImplementation(mp2, (IMP)hook_ptSelect);
        Method mp3 = class_getInstanceMethod(ptCls, sel_registerName("configurationWithID:updatedFormat:didBecomeLiveForInput:"));
        if (mp3) g_origPTLive = method_setImplementation(mp3, (IMP)hook_ptLive);
        Method mp4 = class_getInstanceMethod(ptCls, sel_registerName("renderSampleBuffer:forInput:"));
        if (mp4) { g_origPTRender = method_setImplementation(mp4, (IMP)hook_ptRender); hlog("Hooked BWPixelTransferNode (software scaler/rotator)"); }
    }
    Class gCls = objc_getClass("BWGraph");
    if (gCls) {
        Method mg0 = class_getInstanceMethod(gCls, sel_registerName("addNode:error:"));
        if (mg0) g_origGraphAddNode = method_setImplementation(mg0, (IMP)hook_graphAddNode);
        Method mg1 = class_getInstanceMethod(gCls, sel_registerName("start:"));
        if (mg1) g_origGraphStart = method_setImplementation(mg1, (IMP)hook_graphStart);
        Method mg2 = class_getInstanceMethod(gCls, sel_registerName("commitConfigurationWithID:error:"));
        if (mg2) g_origGraphCommit = method_setImplementation(mg2, (IMP)hook_graphCommit);
        hlog("Hooked BWGraph addNode/start/commit");
    }
    Class srcCls = objc_getClass("BWMultiStreamCameraSourceNode");
    if (srcCls) {
        Method ms1 = class_getInstanceMethod(srcCls, sel_registerName("allocateOrReuseBufferPoolsFromSourceNode:"));
        if (ms1) g_origSrcAllocPools = method_setImplementation(ms1, (IMP)hook_srcAllocPools);
        Method ms2 = class_getInstanceMethod(srcCls, sel_registerName("didSelectFormat:forOutput:"));
        if (ms2) g_origSrcDidSelectFmt = method_setImplementation(ms2, (IMP)hook_srcDidSelectFmt);
        hlog("Hooked BWMultiStreamCameraSourceNode allocPools/didSelectFmt");
    }
    Class pcCls = objc_getClass("FigCaptureSessionParsedConfiguration");
    if (pcCls) {
        Method mpc = class_getInstanceMethod(pcCls, sel_registerName("initWithSessionConfiguration:clientSetsUserInitiatedCaptureRequestTime:restrictions:"));
        if (mpc) { g_origParsedCfgInit = method_setImplementation(mpc, (IMP)hook_parsedCfgInit); hlog("Hooked ParsedSessionCfg init"); }
    }
    Class iqCls = objc_getClass("BWImageQueueSinkNode");
    if (iqCls) {
        Method m4 = class_getInstanceMethod(iqCls, sel_registerName("renderSampleBuffer:forInput:"));
        if (m4) { g_origImgQRender = method_setImplementation(m4, (IMP)hook_imgQRender); hlog("Hooked BWImageQueueSinkNode renderSampleBuffer"); }
        Method m5 = class_getInstanceMethod(iqCls, sel_registerName("handleDroppedSample:forInput:"));
        if (m5) g_origImgQDrop = method_setImplementation(m5, (IMP)hook_imgQDrop);
        Method m6 = class_getInstanceMethod(iqCls, sel_registerName("configurationWithID:updatedFormat:didBecomeLiveForInput:"));
        if (m6) g_origImgQLive = method_setImplementation(m6, (IMP)hook_imgQLive);
        Method m7 = class_getInstanceMethod(iqCls, sel_registerName("prepareForCurrentConfigurationToBecomeLive"));
        if (m7) g_origImgQPrep = method_setImplementation(m7, (IMP)hook_imgQPrep);
    }
    Class pCls = objc_getClass("FigCapturePipeline");
    if (pCls) {
        Method mpa = class_getInstanceMethod(pCls, sel_registerName("addNode:error:"));
        if (mpa) g_origPipeAddNode = method_setImplementation(mpa, (IMP)hook_pipeAddNode);
    }
    Class pspCls = objc_getClass("FigCapturePreviewSinkPipeline");
    if (pspCls) {
        Method mpi = class_getInstanceMethod(pspCls, sel_registerName("initWithConfiguration:sourcePreviewOutput:imageQueueSinkNode:graph:name:inferenceScheduler:captureDevice:previewTapDelegate:zoomPIPOverlayDelegate:sourceStillImageOutputsByPortType:"));
        if (mpi) {
            g_origPrevPipeInit = method_setImplementation(mpi, (IMP)hook_prevPipeInit);
            hlog("Hooked FigCapturePreviewSinkPipeline init");
        }
        Method mpp = class_getInstanceMethod(pspCls, sel_registerName("imageQueueUpdatedPayloadToBeSentAfterCommitConfiguration"));
        if (mpp) g_origIQPayload = method_setImplementation(mpp, (IMP)hook_iqPayload);
    }
    Class fcsCls = objc_getClass("BWFigCaptureSession");
    if (fcsCls) {
        Method mfe = class_getInstanceMethod(fcsCls, sel_registerName("imageQueueSinkNode:didAttemptToEnqueuePreviewSampleBuffer:withSuccess:"));
        if (mfe) g_origIQEnq = method_setImplementation(mfe, (IMP)hook_iqEnq);
    }
    Class ppCls = objc_getClass("FigCaptureSessionPreviewSinkPipeline");
    if (ppCls) {
        Method mp = class_getInstanceMethod(ppCls, sel_registerName("setPreviewRunning:"));
        if (mp) { g_origPrevPipeSetRunning = method_setImplementation(mp, (IMP)hook_prevPipeSetRunning); hlog("Hooked PreviewSinkPipeline setPreviewRunning"); }
    }
}
