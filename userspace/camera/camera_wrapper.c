#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    (void)argc;
    setenv("DYLD_INSERT_LIBRARIES", "/var/local/lib/sweet_camera_hook.dylib", 1);
    execv("/Applications/Camera.app/Camera.real", argv);
    return 127;
}
