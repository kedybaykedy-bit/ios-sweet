#include <stdlib.h>
#include <unistd.h>
int main(int argc, char **argv) {
    setenv("DYLD_INSERT_LIBRARIES", "/var/local/lib/sweet_noari.dylib", 1);
    argv[0] = "/usr/libexec/locationd";
    execv("/usr/libexec/sweet_loc/locationd", argv);
    return 127;
}
