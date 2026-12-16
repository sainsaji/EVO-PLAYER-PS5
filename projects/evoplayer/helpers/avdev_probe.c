/*
 * avdev_probe.c - read the HDMI device capability block (research, read only).
 *
 * libSceVideoOut (13.60, 0x15c70) builds the supported-output-mode mask that
 * sceVideoOutIsOutputSupported answers from by calling libSceAvSetting
 * sceAvControlGetDeviceInfo(0x7000, buf) and reading the mask at buf+0x18.
 * Before that it loads sysmodule 0x80000021 and calls AvSetting export
 * Jhcj4HDIw04 (an init wrapper) with 1.
 *
 * This payload does the same reads and writes the raw bytes to
 * /data/avdev_probe.txt. It changes no output mode and opens no video handle
 * (sceVideoOutOpen from a payload panics the console).
 *
 * Offsets are for the 13.60 libSceAvSetting.sprx (used only if the name
 * lookup fails); the payload refuses any other firmware.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <ps5/kernel.h>

int sceKernelLoadStartModule(const char *name, size_t argc, const void *argv,
                             unsigned int flags, void *opt, int *res);

#define FW_1360           0x13600007u
#define OFF_INIT          0x6b50   /* Jhcj4HDIw04 */
#define OFF_GET_DEVINFO   0x6b60   /* 3JTfX4nYjrc = sceAvControlGetDeviceInfo */
#define SENTINEL          0xA5

static void dump(FILE *f, const char *tag, const uint8_t *p, unsigned n)
{
    for (unsigned off = 0; off < n; off += 16) {
        fprintf(f, "%s +%03x", tag, off);
        for (unsigned i = 0; i < 16 && off + i < n; ++i)
            fprintf(f, " %02x", p[off + i]);
        fprintf(f, "\n");
    }
}

/* How many bytes the call wrote: the last byte that is no longer the sentinel. */
static unsigned written(const uint8_t *p, unsigned n)
{
    while (n > 0 && p[n - 1] == SENTINEL)
        --n;
    return n;
}

int main(void)
{
    FILE *f = fopen("/data/avdev_probe.txt", "w");
    if (!f)
        return 1;
    uint32_t fw = kernel_get_fw_version();
    fprintf(f, "fw=%08x\n", fw);
    if (fw != FW_1360) {
        fprintf(f, "unsupported firmware, stopping\n");
        fclose(f);
        return 2;
    }

    int res = 0;
    int mod = sceKernelLoadStartModule("/system/common/lib/libSceAvSetting.sprx", 0, NULL, 0, NULL, &res);
    fprintf(f, "load libSceAvSetting mod=%#x res=%#x\n", (unsigned)mod, (unsigned)res);
    uint32_t h = 0;
    if (kernel_dynlib_handle(-1, "libSceAvSetting.sprx", &h) || !h) {
        fprintf(f, "no handle\n");
        fclose(f);
        return 3;
    }
    intptr_t base = kernel_dynlib_mapbase_addr(-1, h);
    fprintf(f, "handle=%#x base=%#lx\n", h, (long)base);

    int (*init)(int) = (int (*)(int))kernel_dynlib_dlsym(-1, h, "Jhcj4HDIw04");
    int (*get)(int, void *) = (int (*)(int, void *))kernel_dynlib_dlsym(-1, h, "sceAvControlGetDeviceInfo");
    fprintf(f, "dlsym init=%p get=%p\n", (void *)init, (void *)get);
    if (!init && base)
        init = (int (*)(int))(base + OFF_INIT);
    if (!get && base)
        get = (int (*)(int, void *))(base + OFF_GET_DEVINFO);
    if (!init || !get) {
        fprintf(f, "unresolved\n");
        fclose(f);
        return 4;
    }
    fflush(f);

    /* init(1) (base+0x6b50) killed the payload on 13.60 - skipped; the
     * device-info read is tried without it. */
    (void)init;

    static const int ports[] = { 0x7000, 0x7004 };
    for (unsigned i = 0; i < sizeof ports / sizeof ports[0]; ++i) {
        static uint8_t buf[0x1000];
        memset(buf, SENTINEL, sizeof buf);
        int rc = get(ports[i], buf);
        unsigned n = written(buf, sizeof buf);
        fprintf(f, "GetDeviceInfo(%#x) rc=%#x wrote~%u bytes\n", (unsigned)ports[i], (unsigned)rc, n);
        if (rc >= 0) {
            char tag[16];
            snprintf(tag, sizeof tag, "dev%04x", (unsigned)ports[i]);
            dump(f, tag, buf, n < 0x40 ? 0x40 : (n + 15) & ~15u);
            if (ports[i] == 0x7000)
                fprintf(f, "mode mask (buf+0x18) = %#llx\n",
                        (unsigned long long)*(uint64_t *)(buf + 0x18));
        }
        fflush(f);
    }
    fprintf(f, "done\n");
    fclose(f);
    return 0;
}
