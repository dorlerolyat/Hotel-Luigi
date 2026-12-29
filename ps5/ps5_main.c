/* PS5 entry point for Hotel-Luigi (native static recompilation of Luigi's Mansion 3). */
#ifdef __PS5__
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ps5platform/klog.h>

int ag_host_main(int argc, char **argv);
void plat_exit_process(int code);
void ps5_tsc_init(void);
int sceSystemServiceHideSplashScreen(void);

extern char g_ps5_exe_path[1024];

static int dir_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
static int file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void start_stdout_log(const char *logpath) {
    /* On PS5 /data UFS writes stall 75-900 ms per flush, throttling the render thread to ~1 FPS.
     * Keep stdout silent/non-blocking by default for full 60 FPS gameplay; set HL_PS5_LOG=1 in
     * config/env.txt when verbose logging to hotel-luigi.log is needed. */
    const char *en = getenv("HL_PS5_LOG");
    if (en && atoi(en) != 0) {
        FILE *f = freopen(logpath, "w", stdout);
        if (f) setvbuf(stdout, NULL, _IOFBF, 65536);
    }
}

void catchReturnFromMain(int status) {
    plat_exit_process(status);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    ps5_tsc_init();
    /* RADV sparse zerofill prevents GPU page faults on unbound sparse ranges */
    setenv("RADV_PS5_SPARSE_ZEROFILL", "1", 0);
    ps5_klog_capture_stderr("[lm3] ");
    int splash = sceSystemServiceHideSplashScreen();
    fprintf(stderr, "hotel-luigi-ps5: starting (splash=%d)\n", splash);

    /* Locate game data folder (writable root for saves, logs, shader cache, config) */
    static char root[256];
    const char *env_root = getenv("HL_PS5_ROOT");
    if (env_root && env_root[0] && dir_exists(env_root)) {
        snprintf(root, sizeof root, "%s", env_root);
    }
    static const char *const candidates[] = {
        "/mnt/usb0/hotel-luigi",
        "/mnt/usb1/hotel-luigi",
        "/mnt/ext1/hotel-luigi",
        "/mnt/ext0/hotel-luigi",
        "/mnt/ext1/homebrew/PPSA99413/hotel-luigi",
        "/mnt/ext0/homebrew/PPSA99413/hotel-luigi",
        "/data/hotel-luigi",
    };
    for (size_t i = 0; !root[0] && i < sizeof candidates / sizeof candidates[0]; i++) {
        if (dir_exists(candidates[i])) snprintf(root, sizeof root, "%s", candidates[i]);
    }
    if (!root[0]) {
        mkdir("/data/hotel-luigi", 0755);
        if (dir_exists("/data/hotel-luigi")) snprintf(root, sizeof root, "/data/hotel-luigi");
    }
    if (!root[0]) {
        fprintf(stderr, "hotel-luigi-ps5: FATAL: no writable data folder found\n");
        plat_exit_process(71);
    }

    /* Prepare runtime subdirectories */
    char sub[512];
    snprintf(sub, sizeof sub, "%s/build", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/build/run", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/userdata", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/config", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/cache", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/cache/vk", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/cache/vk/spv", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/cache/vk/stage", root); mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/cache/vk_containers2", root); mkdir(sub, 0755);

    /* Optional user overrides in <root>/config/env.txt (KEY=value per line) — read before log setup so HL_PS5_LOG works */
    char envpath[512];
    snprintf(envpath, sizeof envpath, "%s/config/env.txt", root);
    FILE *ef = fopen(envpath, "r");
    if (ef) {
        char line[512];
        while (fgets(line, sizeof line, ef)) {
            line[strcspn(line, "\r\n")] = 0;
            if (!line[0] || line[0] == '#') continue;
            char *eq = strchr(line, '=');
            if (eq) { *eq = 0; setenv(line, eq + 1, 1); fprintf(stderr, "hotel-luigi-ps5: env %s=%s\n", line, eq + 1); }
        }
        fclose(ef);
    }

    char logpath[512];
    snprintf(logpath, sizeof logpath, "%s/hotel-luigi.log", root);
    start_stdout_log(logpath);
    fprintf(stderr, "hotel-luigi-ps5: data root = %s, log = %s\n", root, logpath);
    printf("hotel-luigi-ps5: data root = %s\n", root);

    /* Find exefs/main.elf, romfs/, aoc/ (DLC), and fonts/ */
    static char elf[512], rom[512], aoc[512], fonts[512], udata[512], vkcache[512], vkcont[512];
    snprintf(elf, sizeof elf, "%s/targets/exefs/main.elf", root);
    if (!file_exists(elf)) snprintf(elf, sizeof elf, "/app0/targets/exefs/main.elf");
    snprintf(rom, sizeof rom, "%s/targets/romfs", root);
    if (!dir_exists(rom)) snprintf(rom, sizeof rom, "/app0/targets/romfs");
    snprintf(aoc, sizeof aoc, "%s/targets/aoc", root);
    if (!dir_exists(aoc)) snprintf(aoc, sizeof aoc, "/app0/targets/aoc");
    snprintf(fonts, sizeof fonts, "%s/fonts", root);
    if (!dir_exists(fonts)) snprintf(fonts, sizeof fonts, "/app0/fonts");
    snprintf(udata, sizeof udata, "%s/userdata", root);
    snprintf(vkcache, sizeof vkcache, "%s/cache/vk", root);
    snprintf(vkcont, sizeof vkcont, "%s/cache/vk_containers2", root);

    printf("hotel-luigi-ps5: elf=%s (exists=%d)\n", elf, file_exists(elf));
    printf("hotel-luigi-ps5: romfs=%s (exists=%d)\n", rom, dir_exists(rom));
    printf("hotel-luigi-ps5: aoc=%s (exists=%d)\n", aoc, dir_exists(aoc));
    printf("hotel-luigi-ps5: fonts=%s (exists=%d)\n", fonts, dir_exists(fonts));
    printf("hotel-luigi-ps5: userdata=%s vk_cache=%s\n", udata, vkcache);

    /* Must match PROJECT_PROGRAM ("hotel-luigi-runtime") so nnaudio.c enables host audio volume! */
    snprintf(g_ps5_exe_path, sizeof g_ps5_exe_path, "%s/build/hotel-luigi-runtime", root);
    setenv("AG_RENDERER", "vk", 0);
    setenv("AG_ROMFS", rom, 0);
    setenv("AG_AOC", aoc, 0);
    setenv("AG_FONTS", fonts, 0);
    setenv("AG_USERDATA", udata, 0);
    setenv("AG_VK_CACHE", vkcache, 0);
    setenv("AG_VK_CONTAINERS", vkcont, 0);
    setenv("AG_VOLUME", "100", 0);
    setenv("AG_TITLE", "Hotel-Luigi PS5", 0);
    setenv("AG_VK_MISSING", "warn", 0);
    setenv("AG_MOVIE", "0", 0);
    setenv("AG_PCORES", "0", 0);
    setenv("AG_CODE_PREFETCH", "0", 0);
    setenv("AG_VK_WORKERS", "3", 0);
    setenv("AG_VK_BARRIER", "0", 0);
    setenv("AG_VK_HANDOVER", "0", 0);
    setenv("AG_VK_WATCHDOG", "5", 0);

    snprintf(sub, sizeof sub, "%s/build/run", root);
    if (chdir(sub) != 0) printf("hotel-luigi-ps5: chdir(%s) failed: %d\n", sub, errno);
    fflush(stdout);

    char *args[] = { g_ps5_exe_path, elf, NULL };
    int rc = ag_host_main(2, args);
    printf("hotel-luigi-ps5: ag_host_main returned %d\n", rc);
    fflush(stdout);
    return rc;
}
#endif
