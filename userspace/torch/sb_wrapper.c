#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    (void)argc;
    setenv("DYLD_INSERT_LIBRARIES", "/var/local/lib/sweet_torch_hook.dylib", 1);
    execv("/System/Library/CoreServices/SpringBoard.app/SpringBoard.real", argv);
    return 127;
}
