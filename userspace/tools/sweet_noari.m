#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>

extern bool orig_ice_start(void *self) __asm__("__ZN3ice6Client5startEv");
extern int orig_ari_reg(const char *name, int *out_id, void *q, uint32_t a, uint32_t b)
    __asm__("__ZN7AriHost14RegisterClientEPKcPiP16dispatch_queue_sjj");
extern int orig_ari_xpc_reg(void *self, const char *name, uint32_t *out_id, uint32_t a)
    __asm__("__ZN3Ari12AriClientXpc14registerClientEPKcPjj");

static void logf_line(const char *s) {
    int fd = open("/var/tmp/loc_noari.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        write(fd, s, strlen(s));
        close(fd);
    }
}

static id nil_imp(id self, SEL _cmd, ...) { return nil; }
static BOOL no_bool_imp(id self, SEL _cmd) { return NO; }

static void hook_inits(const char *cls_name) {
    Class c = objc_getClass(cls_name);
    if (!c) return;
    unsigned int n = 0;
    Method *ml = class_copyMethodList(c, &n);
    for (unsigned int i = 0; i < n; i++) {
        const char *name = sel_getName(method_getName(ml[i]));
        if (strncmp(name, "init", 4) == 0 || strncmp(name, "_init", 5) == 0) {
            method_setImplementation(ml[i], (IMP)nil_imp);
        }
    }
    free(ml);
}

static id (*orig_ledger_init)(id, SEL, long long, long long, id) = NULL;
static id safe_ledger_init(id self, SEL _cmd, long long a, long long b, id cfg) {
    @try {
        return orig_ledger_init(self, _cmd, a, b, cfg);
    } @catch (NSException *ex) {
        return nil;
    }
}

__attribute__((constructor))
static void noari_init(void) {
    logf_line("INIT v12: loaded\n");
    hook_inits("CKContainer");
    hook_inits("CKSyncEngine");
    hook_inits("CKSyncEngineConfiguration");
    Class ck = objc_getClass("CKContainer");
    if (ck) {
        Method m1 = class_getClassMethod(ck, sel_registerName("containerWithIdentifier:"));
        if (m1) method_setImplementation(m1, (IMP)nil_imp);
        Method m2 = class_getClassMethod(ck, sel_registerName("defaultContainer"));
        if (m2) method_setImplementation(m2, (IMP)nil_imp);
    }
    Class cl = objc_getClass("CLConditionLedger");
    if (cl) {
        Method lm = class_getInstanceMethod(cl, sel_registerName("initWithStoreType:domain:monitorConfiguration:"));
        if (lm) {
            orig_ledger_init = (void *)method_getImplementation(lm);
            method_setImplementation(lm, (IMP)safe_ledger_init);
        }
    }
    /* Cleanly disable CLHarvesterService via +isSupported -> NO */
    Class hs = objc_getClass("CLHarvesterService");
    if (hs) {
        Class meta = object_getClass(hs);
        SEL isSup = sel_registerName("isSupported");
        if (!class_addMethod(meta, isSup, (IMP)no_bool_imp, "B@:")) {
            Method m = class_getClassMethod(hs, isSup);
            if (m) method_setImplementation(m, (IMP)no_bool_imp);
        }
        logf_line("INIT v12: disabled +[CLHarvesterService isSupported]\n");
    }
}

static bool my_ice_start(void *self) {
    logf_line("HOOK: blocked ice::Client::start()\n");
    return false;
}

static int my_ari_reg(const char *name, int *out_id, void *q, uint32_t a, uint32_t b) {
    if (out_id) *out_id = -1;
    return 0;
}

static int my_ari_xpc_reg(void *self, const char *name, uint32_t *out_id, uint32_t a) {
    if (out_id) *out_id = 0;
    return -1;
}

#define DYLD_INTERPOSE(_repl, _orig) \
    __attribute__((used)) static struct { const void *repl; const void *orig; } \
    _interpose_##_orig __attribute__((section("__DATA,__interpose"))) = { (const void *)(_repl), (const void *)(_orig) }

DYLD_INTERPOSE(my_ice_start, orig_ice_start);
DYLD_INTERPOSE(my_ari_reg, orig_ari_reg);
DYLD_INTERPOSE(my_ari_xpc_reg, orig_ari_xpc_reg);
