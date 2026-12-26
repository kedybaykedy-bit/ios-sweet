/*
 * SweetCamera.m — Native iOS 26 Dual-Camera App for Redmi Note 10 Pro (sweet)
 *
 * Connects to /var/tmp/sweet-cam.sock (sweet-camd):
 *   - Live portrait preview (Front IMX471 + Rear S5KHM2)
 *   - Front/Rear camera switcher
 *   - Torch/Flash toggle via /var/tmp/sweet-torch.sock
 *   - Shutter button -> saves directly to iOS Photos gallery (UIImageWriteToSavedPhotosAlbum)
 */
#import <UIKit/UIKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Photos/Photos.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>
#include <pthread.h>

#define SOCK_PATH   "/var/tmp/sweet-cam.sock"
#define TORCH_SOCK  "/var/tmp/sweet-torch.sock"
#define FRAME_MAGIC 0x5343414du

struct frame_hdr {
    uint32_t magic;
    uint16_t w;
    uint16_t h;
    uint32_t bytes;
};

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

static void set_torch(int on) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct sockaddr_un sun; memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strncpy(sun.sun_path, TORCH_SOCK, sizeof(sun.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) == 0) {
        const char *msg = on ? "1\n" : "0\n";
        (void)write(fd, msg, 2);
    }
    close(fd);
}

@interface SweetCameraVC : UIViewController {
    int _sock;
    volatile int _running;
    int _isRear;
    int _torchOn;
}
@property (nonatomic, strong) UIImageView *previewView;
@property (nonatomic, strong) UIImageView *thumbView;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) UIButton *torchBtn;
@property (nonatomic, strong) UIButton *flipBtn;
@property (nonatomic, strong) UIButton *shutterBtn;
@property (nonatomic, strong) UIView *flashOverlay;
@property (nonatomic, strong) UIImage *latestImage;
@end

@implementation SweetCameraVC

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UIStatusBarStyleLightContent;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    _sock = -1;
    _running = 0;
    _isRear = 0; /* start with fast Front IMX471 */
    _torchOn = 0;
    self.view.backgroundColor = [UIColor blackColor];

    CGRect b = self.view.bounds;

    /* Live full-screen viewfinder */
    self.previewView = [[UIImageView alloc] initWithFrame:b];
    self.previewView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.previewView.contentMode = UIViewContentModeScaleAspectFill;
    self.previewView.clipsToBounds = YES;
    self.previewView.backgroundColor = [UIColor blackColor];
    [self.view addSubview:self.previewView];

    /* White shutter flash overlay */
    self.flashOverlay = [[UIView alloc] initWithFrame:b];
    self.flashOverlay.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.flashOverlay.backgroundColor = [UIColor whiteColor];
    self.flashOverlay.alpha = 0.0;
    self.flashOverlay.userInteractionEnabled = NO;
    [self.view addSubview:self.flashOverlay];

    /* Top bar */
    self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake((b.size.width - 180)/2, 54, 180, 32)];
    self.statusLabel.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleRightMargin;
    self.statusLabel.textAlignment = NSTextAlignmentCenter;
    self.statusLabel.textColor = [UIColor whiteColor];
    self.statusLabel.font = [UIFont boldSystemFontOfSize:14];
    self.statusLabel.backgroundColor = [[UIColor blackColor] colorWithAlphaComponent:0.45];
    self.statusLabel.layer.cornerRadius = 16;
    self.statusLabel.clipsToBounds = YES;
    self.statusLabel.text = @"ÖN KAMERA";
    [self.view addSubview:self.statusLabel];

    self.torchBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    self.torchBtn.frame = CGRectMake(20, 50, 44, 44);
    self.torchBtn.backgroundColor = [[UIColor blackColor] colorWithAlphaComponent:0.45];
    self.torchBtn.layer.cornerRadius = 22;
    [self.torchBtn setTitle:@"⚡" forState:UIControlStateNormal];
    self.torchBtn.titleLabel.font = [UIFont systemFontOfSize:20];
    [self.torchBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [self.torchBtn addTarget:self action:@selector(toggleTorch) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:self.torchBtn];

    /* Bottom controls container */
    CGFloat barH = 140;
    UIView *bar = [[UIView alloc] initWithFrame:CGRectMake(0, b.size.height - barH, b.size.width, barH)];
    bar.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleTopMargin;
    bar.backgroundColor = [[UIColor blackColor] colorWithAlphaComponent:0.45];
    [self.view addSubview:bar];

    /* Last photo thumbnail */
    self.thumbView = [[UIImageView alloc] initWithFrame:CGRectMake(28, 34, 54, 54)];
    self.thumbView.backgroundColor = [UIColor colorWithWhite:0.18 alpha:1.0];
    self.thumbView.contentMode = UIViewContentModeScaleAspectFill;
    self.thumbView.clipsToBounds = YES;
    self.thumbView.layer.cornerRadius = 10;
    self.thumbView.layer.borderWidth = 1.5;
    self.thumbView.layer.borderColor = [[UIColor whiteColor] colorWithAlphaComponent:0.6].CGColor;
    [bar addSubview:self.thumbView];

    /* Shutter ring + button */
    UIView *ring = [[UIView alloc] initWithFrame:CGRectMake((b.size.width - 78)/2, 22, 78, 78)];
    ring.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleRightMargin;
    ring.layer.cornerRadius = 39;
    ring.layer.borderWidth = 4;
    ring.layer.borderColor = [UIColor whiteColor].CGColor;
    [bar addSubview:ring];

    self.shutterBtn = [UIButton buttonWithType:UIButtonTypeCustom];
    self.shutterBtn.frame = CGRectMake(6, 6, 66, 66);
    self.shutterBtn.backgroundColor = [UIColor whiteColor];
    self.shutterBtn.layer.cornerRadius = 33;
    [self.shutterBtn addTarget:self action:@selector(capturePhoto) forControlEvents:UIControlEventTouchUpInside];
    [ring addSubview:self.shutterBtn];

    /* Flip camera button */
    self.flipBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    self.flipBtn.frame = CGRectMake(b.size.width - 82, 34, 54, 54);
    self.flipBtn.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin;
    self.flipBtn.backgroundColor = [[UIColor whiteColor] colorWithAlphaComponent:0.2];
    self.flipBtn.layer.cornerRadius = 27;
    [self.flipBtn setTitle:@"🔄" forState:UIControlStateNormal];
    self.flipBtn.titleLabel.font = [UIFont systemFontOfSize:24];
    [self.flipBtn addTarget:self action:@selector(flipCamera) forControlEvents:UIControlEventTouchUpInside];
    [bar addSubview:self.flipBtn];

    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(startStream)
                                                 name:UIApplicationDidBecomeActiveNotification object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(stopStream)
                                                 name:UIApplicationWillResignActiveNotification object:nil];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self startStream];
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    [self stopStream];
}

- (void)startStream {
    if (_running) return;
    _running = 1;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [self streamLoop];
    });
}

- (void)stopStream {
    _running = 0;
    if (_sock >= 0) {
        char q = 'Q';
        (void)write(_sock, &q, 1);
        shutdown(_sock, SHUT_RDWR);
        close(_sock);
        _sock = -1;
    }
    if (_torchOn) {
        _torchOn = 0;
        set_torch(0);
    }
}

- (void)flipCamera {
    _isRear = !_isRear;
    self.statusLabel.text = _isRear ? @"ARKA 108MP (yükleniyor...)" : @"ÖN KAMERA";
    if (_sock >= 0) {
        char c = _isRear ? 'R' : 'F';
        (void)write(_sock, &c, 1);
    }
}

- (void)toggleTorch {
    _torchOn = !_torchOn;
    set_torch(_torchOn);
    self.torchBtn.backgroundColor = _torchOn
        ? [UIColor colorWithRed:1.0 green:0.8 blue:0.0 alpha:0.9]
        : [[UIColor blackColor] colorWithAlphaComponent:0.45];
}

- (void)capturePhoto {
    UIImage *img = self.latestImage;
    if (!img) return;
    self.flashOverlay.alpha = 0.85;
    [UIView animateWithDuration:0.25 animations:^{ self.flashOverlay.alpha = 0.0; }];
    self.thumbView.image = img;
    UIImageWriteToSavedPhotosAlbum(img, self, @selector(image:didFinishSavingWithError:contextInfo:), NULL);
    /* Also save PNG backup in /var/mobile/Media/DCIM/SweetCamera/ */
    NSString *dir = @"/var/mobile/Media/DCIM/SweetCamera";
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *path = [NSString stringWithFormat:@"%@/IMG_%ld.jpg", dir, (long)time(NULL)];
    [UIImageJPEGRepresentation(img, 0.92) writeToFile:path atomically:YES];
}

- (void)image:(UIImage *)image didFinishSavingWithError:(NSError *)error contextInfo:(void *)ctx {
    NSString *orig = _isRear ? @"ARKA 108MP" : @"ÖN KAMERA";
    self.statusLabel.text = error ? @"Kaydedildi (DCIM)" : @"Fotoğraflar'a Kaydedildi ✓";
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        self.statusLabel.text = orig;
    });
}

- (void)streamLoop {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { _running = 0; return; }
    struct sockaddr_un sun; memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strncpy(sun.sun_path, SOCK_PATH, sizeof(sun.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
        close(fd);
        _running = 0;
        dispatch_async(dispatch_get_main_queue(), ^{
            self.statusLabel.text = @"sweet-camd kapalı!";
        });
        return;
    }
    _sock = fd;
    char cmd = _isRear ? 'R' : 'F';
    (void)write(fd, &cmd, 1);

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    size_t cap = 436 * 582 * 4;
    uint8_t *buf = malloc(cap);

    __block volatile int32_t uiBusy = 0;
    while (_running) {
        @autoreleasepool {
            struct frame_hdr hdr;
            if (read_all(fd, &hdr, sizeof(hdr)) != 0) break;
            if (hdr.magic != FRAME_MAGIC || hdr.bytes == 0 || hdr.bytes > 4 * 1024 * 1024) break;
            if (hdr.bytes > cap) {
                cap = hdr.bytes;
                buf = realloc(buf, cap);
                if (!buf) break;
            }
            if (read_all(fd, buf, hdr.bytes) != 0) break;
            if (uiBusy) continue;

            NSData *data = [NSData dataWithBytes:buf length:hdr.bytes];
            CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
            CGImageRef cg = CGImageCreate(hdr.w, hdr.h, 8, 32, (size_t)hdr.w * 4, cs,
                                          kCGBitmapByteOrderDefault | kCGImageAlphaNoneSkipLast,
                                          prov, NULL, false, kCGRenderingIntentDefault);
            UIImage *img = cg ? [UIImage imageWithCGImage:cg] : nil;
            if (cg) CGImageRelease(cg);
            if (prov) CGDataProviderRelease(prov);

            if (img) {
                int rearNow = _isRear;
                uiBusy = 1;
                dispatch_async(dispatch_get_main_queue(), ^{
                    self.latestImage = img;
                    self.previewView.image = img;
                    if ([self.statusLabel.text containsString:@"yükleniyor"]) {
                        self.statusLabel.text = rearNow ? @"ARKA 108MP" : @"ÖN KAMERA";
                    }
                    uiBusy = 0;
                });
            }
        }
    }

    free(buf);
    CGColorSpaceRelease(cs);
    if (_sock == fd) { close(fd); _sock = -1; }
    _running = 0;
}

@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow *window;
@end

@implementation AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)opts {
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.window.rootViewController = [[SweetCameraVC alloc] init];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
