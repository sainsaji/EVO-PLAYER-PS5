/*
 * proc_who.c - fingerprint the unnamed payload processes (read only).
 *
 * Every elfldr payload is called 'payload.elf' in the process list, and its
 * image is not a dynlib, so this names them by what they have loaded: for
 * each live pid in 290..400 it logs which of a list of system libraries are
 * mapped (kernel_dynlib_handle), and how many file descriptors are open.
 * Nothing is read from library code. Logs to /data/proc_who.log.
 */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include <ps5/kernel.h>

static const char *const k_mods[] = {
    "libSceAvcap2.sprx", "libSceResourceArbitrator.sprx", "libSceVideoOut.sprx",
    "libSceAudioOut.sprx", "libSceNet.sprx", "libSceSysmodule.sprx",
    "libSceAgc.sprx", "libSceAvSetting.sprx", "libSceSystemService.sprx",
    "libSceNetCtl.sprx", "libSceVideoRecording.sprx", "libSceShareUtility.sprx",
    "libSceUserService.sprx", "libSceIpmi.sprx", "libSceVideoCoreServerInterface.sprx",
};

int main(void)
{
    FILE *f = fopen("/data/proc_who.log", "w");
    if (!f)
        return 1;
    fprintf(f, "me pid %d\n", getpid());
    for (pid_t pid = 290; pid <= 400; ++pid) {
        if (!kernel_get_proc(pid))
            continue;
        int fds = 0;
        for (int fd = 0; fd < 256; ++fd)
            if (kernel_get_proc_file(pid, fd))
                ++fds;
        fprintf(f, "pid %d fds=%d", pid, fds);
        for (unsigned i = 0; i < sizeof k_mods / sizeof k_mods[0]; ++i) {
            uint32_t h = 0;
            if (kernel_dynlib_handle(pid, k_mods[i], &h) == 0 && h)
                fprintf(f, " +%s", k_mods[i]);
        }
        fprintf(f, "\n");
        fflush(f);
    }
    fprintf(f, "done\n");
    fclose(f);
    return 0;
}
