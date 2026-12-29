#include <stdio.h>

__attribute__((import_module("env"), import_name("host_log"))) int host_log(const char *p, int len);

int main(void)
{
    const char *msg = "wasiapp: WASI libc _start running";
    host_log(msg, 35);
    printf("wasiapp: hello from WASI stdout\n");
    FILE *f = fopen("/apps/wasiapp/wasi_out.txt", "w");
    if (f) {
        fputs("written by wasi-libc inside app dir\n", f);
        fclose(f);
        host_log("wasiapp: wrote wasi_out.txt", 27);
    } else {
        host_log("wasiapp: fopen failed", 20);
    }
    return 0;
}
