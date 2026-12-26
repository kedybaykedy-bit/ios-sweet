#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <sys/stat.h>
#import <unistd.h>

static void ensure_dir(NSString *path, uid_t uid, gid_t gid) {
    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:path withIntermediateDirectories:YES attributes:nil error:nil];
    chown([path UTF8String], uid, gid);
    chmod([path UTF8String], 0755);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s /Applications/Foo.app | --uninstall <bundle_id>\n", argv[0]);
            return 2;
        }
        Class wsCls = NSClassFromString(@"LSApplicationWorkspace");
        id ws = ((id(*)(id, SEL))objc_msgSend)(wsCls, sel_registerName("defaultWorkspace"));

        if (strcmp(argv[1], "--uninstall") == 0 && argc >= 3) {
            NSString *bid = [NSString stringWithUTF8String:argv[2]];
            BOOL ok = ((BOOL(*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("unregisterApplication:"), [NSURL fileURLWithPath:bid]);
            if (!ok) {
                ok = ((BOOL(*)(id, SEL, id, id))objc_msgSend)(ws, sel_registerName("uninstallApplication:withOptions:"), bid, nil);
            }
            printf("uninstall(%s) -> %d\n", [bid UTF8String], ok);
            return ok ? 0 : 1;
        }

        NSString *appPath = [NSString stringWithUTF8String:argv[1]];
        NSString *plistPath = [appPath stringByAppendingPathComponent:@"Info.plist"];
        NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
        if (!info || !info[@"CFBundleIdentifier"]) {
            fprintf(stderr, "Cannot read CFBundleIdentifier from %s\n", [plistPath UTF8String]);
            return 1;
        }
        NSString *bid = info[@"CFBundleIdentifier"];

        /* Create a dedicated writable container for this app (uid=501 mobile) */
        NSString *containerBase = @"/var/mobile/Containers/Data/Application";
        NSString *containerPath = [containerBase stringByAppendingPathComponent:bid];
        ensure_dir(containerPath, 501, 501);
        ensure_dir([containerPath stringByAppendingPathComponent:@"Documents"], 501, 501);
        ensure_dir([containerPath stringByAppendingPathComponent:@"Library"], 501, 501);
        ensure_dir([containerPath stringByAppendingPathComponent:@"Library/Caches"], 501, 501);
        ensure_dir([containerPath stringByAppendingPathComponent:@"Library/Preferences"], 501, 501);
        ensure_dir([containerPath stringByAppendingPathComponent:@"tmp"], 501, 501);

        NSDictionary *dict = @{
            @"ApplicationType": @"System",
            @"CFBundleIdentifier": bid,
            @"Path": appPath,
            @"Container": containerPath,
            @"IsRemovable": @YES,
            @"SignerIdentity": @"Apple iPhone OS Application Signing",
        };
        BOOL ok = ((BOOL(*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("registerApplicationDictionary:"), dict);
        printf("registerApplicationDictionary(%s, %s, container=%s) -> %d\n",
               [bid UTF8String], [appPath UTF8String], [containerPath UTF8String], ok);
        return ok ? 0 : 1;
    }
}
