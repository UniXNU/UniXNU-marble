/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int dump_file(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "open(%s): %d (%s)\n", path, errno, strerror(errno));
        return 1;
    }
    char buf[16384];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(STDOUT_FILENO, buf + off, (size_t)(n - off));
            if (w <= 0) { close(fd); return 1; }
            off += w;
        }
    }
    close(fd);
    return n < 0 ? 1 : 0;
}

static int check_bundle(const char *path)
{
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    if (!url) { printf("url failed\n"); return 1; }
    CFDictionaryRef info = CFBundleCopyInfoDictionaryInDirectory(url);
    if (!info) {
        printf("CFBundleCopyInfoDictionaryInDirectory(%s) = NULL\n", path);
        CFBundleRef b = CFBundleCreate(NULL, url);
        printf("CFBundleCreate = %p\n", (void *)b);
        if (b) {
            CFStringRef id = CFBundleGetIdentifier(b);
            printf("CFBundleGetIdentifier = %p\n", (void *)id);
            CFRelease(b);
        }
    } else {
        CFShow(info);
        CFRelease(info);
    }
    CFRelease(url);
    return 0;
}

static void print_int(const char *name)
{
    int value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname(name, &value, &size, NULL, 0))
        printf("%s: err=%d (%s)\n", name, errno, strerror(errno));
    else
        printf("%s: %d\n", name, value);
}

static void print_str(const char *name, size_t cap)
{
    char buf[8192];
    if (cap >= sizeof(buf)) cap = sizeof(buf) - 1;
    memset(buf, 0, cap + 1);
    size_t size = cap;
    if (sysctlbyname(name, buf, &size, NULL, 0))
        printf("%s: err=%d (%s)\n", name, errno, strerror(errno));
    else
        printf("%s: %s\n", name, buf);
}

static void print_gestalt(void)
{
    void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
    if (!mg) {
        printf("gestalt: dlopen failed: %s\n", dlerror());
        return;
    }
    bool (*bt_cap)(void) = dlsym(mg, "MobileGestalt_get_bluetoothCapability");
    bool (*btle_cap)(void) = dlsym(mg, "MobileGestalt_get_bluetoothLECapability");
    bool (*wifi_cap)(void) = dlsym(mg, "MobileGestalt_get_wifiCapability");
    bool (*mg_bool)(CFStringRef) = dlsym(mg, "MGGetBoolAnswer");
    CFTypeRef (*mg_copy)(CFStringRef) = dlsym(mg, "MGCopyAnswer");
    printf("gestalt: btCap=%d btleCap=%d wifiCap=%d",
           bt_cap ? (int)bt_cap() : -1,
           btle_cap ? (int)btle_cap() : -1,
           wifi_cap ? (int)wifi_cap() : -1);
    if (mg_bool) {
        printf(" bluetooth=%d bluetooth-le=%d wifi=%d",
               (int)mg_bool(CFSTR("bluetooth")),
               (int)mg_bool(CFSTR("bluetooth-le")),
               (int)mg_bool(CFSTR("wifi")));
    }
    printf("\n");
    if (mg_copy) {
        CFTypeRef addr = mg_copy(CFSTR("BluetoothAddress"));
        if (addr && CFGetTypeID(addr) == CFStringGetTypeID()) {
            char buf[64] = {0};
            CFStringGetCString((CFStringRef)addr, buf, sizeof(buf), kCFStringEncodingUTF8);
            printf("gestalt: BluetoothAddress=%s\n", buf);
        } else {
            printf("gestalt: BluetoothAddress=%s\n", addr ? "<non-string>" : "<null>");
        }
        if (addr) CFRelease(addr);
        CFTypeRef prod = mg_copy(CFSTR("ProductType"));
        if (prod && CFGetTypeID(prod) == CFStringGetTypeID()) {
            char buf[64] = {0};
            CFStringGetCString((CFStringRef)prod, buf, sizeof(buf), kCFStringEncodingUTF8);
            printf("gestalt: ProductType=%s\n", buf);
        }
        if (prod) CFRelease(prod);
    }
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "--dump"))
        return dump_file(argv[2]);
    if (argc > 2 && !strcmp(argv[1], "--bundle"))
        return check_bundle(argv[2]);
    if (argc > 1 && !strcmp(argv[1], "--power"))
        print_int("kern.qbt_power_on");
    print_int("kern.qbt_boot");
    print_str("kern.qbt_firmware", 64);
    print_str("kern.qbt_diag", 8191);
    print_gestalt();
    return 0;
}
