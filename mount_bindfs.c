#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <stdarg.h>
#include <fcntl.h>
#include <notify.h>
#include <copyfile.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <roothide.h>
#include "libjailbreak_min.h"

// ============================================================================
// 全局配置
// ============================================================================

static const char *PREFS_PATH = "/var/mobile/Library/Preferences/com.nan.auto-bindfs.plist";
static const char *DEFAULT_MOUNT_BASE = ".jbroot/bindfs";
static const char *LOG_PATH = "/var/mobile/Library/Logs/mount_bindfs.log";
static const char *LAST_REBOOT_PATH = "/var/mobile/Library/Preferences/com.nan.auto-bindfs.lastreboot";
static int g_log_enabled = 0;

// ============================================================================
// 日志（自动挂载时写到 jbroot/var/mobile/Library/Logs/mount_bindfs.log，可用 Filza 查看）
// ============================================================================

static void blog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    if (!g_log_enabled) return;
    FILE *f = fopen(jbroot(LOG_PATH), "a");
    if (!f) return;
    struct timeval tv; gettimeofday(&tv, NULL);
    struct tm tmv; localtime_r(&tv.tv_sec, &tmv);
    char ts[32]; strftime(ts, sizeof(ts), "%m-%d %H:%M:%S", &tmv);
    fprintf(f, "[%s.%03d] ", ts, (int)(tv.tv_usec / 1000));
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

static void log_begin(void) {
    const char *path = jbroot(LOG_PATH);
    char dir[PATH_MAX];
    strlcpy(dir, path, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; mkdir(dir, 0755); }
    // 日志超过 64KB 就清空，避免无限增长
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 64 * 1024) unlink(path);
    g_log_enabled = 1;
}

// ============================================================================
// 进程检测：找 SpringBoard，读取它的启动时间
// ============================================================================

// 返回 SpringBoard 已运行的秒数；未运行返回 -1
static double springboard_uptime(void) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t size = 0;
    if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || size == 0) return -1;
    size += size / 4;
    struct kinfo_proc *procs = malloc(size);
    if (!procs) return -1;
    if (sysctl(mib, 3, procs, &size, NULL, 0) != 0) { free(procs); return -1; }
    int n = (int)(size / sizeof(struct kinfo_proc));
    double up = -1;
    struct timeval now; gettimeofday(&now, NULL);
    for (int i = 0; i < n; i++) {
        if (strcmp(procs[i].kp_proc.p_comm, "SpringBoard") == 0) {
            struct timeval st = procs[i].kp_proc.p_starttime;
            up = (now.tv_sec - st.tv_sec) + (now.tv_usec - st.tv_usec) / 1e6;
            if (up < 0) up = 0;
            break;
        }
    }
    free(procs);
    return up;
}

// 等桌面真正起来：收到 finishedstartup 通知，或 SpringBoard 已稳定运行 20 秒以上
static int wait_for_springboard_ready(int token, int token_ok, int timeout_sec) {
    for (int waited = 0; waited < timeout_sec * 2; waited++) {
        if (token_ok) {
            int changed = 0;
            if (notify_check(token, &changed) == NOTIFY_STATUS_OK && changed && waited > 0) {
                blog("[=] SpringBoard finishedstartup received");
                return 1;
            }
        }
        double up = springboard_uptime();
        if (up >= 20.0) {
            blog("[=] SpringBoard running for %.1fs, treat as ready", up);
            return 1;
        }
        usleep(500000);
    }
    return 0;
}

// ============================================================================
// 工具函数
// ============================================================================

static int run_cmd(const char *bin, const char *arg1, const char *arg2) {
    pid_t pid = fork();
    if (pid == 0) {
        execl(bin, bin, arg1, arg2, NULL);
        _exit(127);
    }
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void strip_trailing_slash(char *path) {
    if (!path || !*path) return;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
}

static void strip_rootfs_prefix(char *path) {
    if (!path) return;
    if (strncmp(path, "/rootfs/", 8) == 0) {
        memmove(path, path + 7, strlen(path + 7) + 1);
    } else if (strcmp(path, "/rootfs") == 0) {
        strcpy(path, "/");
    }
}

// ============================================================================
// CoreFoundation plist 操作
// ============================================================================

static CFDictionaryRef load_prefs(void) {
    const char *path = jbroot(PREFS_PATH);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    if (!url) return NULL;
    
    CFReadStreamRef stream = CFReadStreamCreateWithFile(NULL, url);
    CFRelease(url);
    if (!stream) return NULL;
    
    if (!CFReadStreamOpen(stream)) {
        CFRelease(stream);
        return NULL;
    }
    
    CFPropertyListRef plist = CFPropertyListCreateWithStream(NULL, stream, 0, kCFPropertyListMutableContainers, NULL, NULL);
    CFReadStreamClose(stream);
    CFRelease(stream);
    
    if (plist && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
        return (CFDictionaryRef)plist;
    }
    if (plist) CFRelease(plist);
    return NULL;
}

static int save_prefs(CFDictionaryRef dict) {
    const char *path = jbroot(PREFS_PATH);
    
    // 创建目录
    char dir[PATH_MAX];
    strlcpy(dir, path, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        // 递归创建目录
        char tmp[PATH_MAX];
        strlcpy(tmp, dir, sizeof(tmp));
        for (char *p = tmp + 1; *p; p++) {
            if (*p == '/') {
                *p = '\0';
                mkdir(tmp, 0755);
                *p = '/';
            }
        }
        mkdir(tmp, 0755);
    }
    
    CFDataRef data = CFPropertyListCreateData(NULL, dict, kCFPropertyListXMLFormat_v1_0, 0, NULL);
    if (!data) return 0;
    
    FILE *f = fopen(path, "wb");
    if (!f) {
        CFRelease(data);
        return 0;
    }
    fwrite(CFDataGetBytePtr(data), 1, CFDataGetLength(data), f);
    fclose(f);
    CFRelease(data);
    
    chown(path, 501, 501);
    chmod(path, 0644);
    return 1;
}

// ============================================================================
// 文件操作
// ============================================================================

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int is_empty_dir(const char *path) {
    DIR *d = opendir(path);
    if (!d) return 1;
    struct dirent *e;
    int count = 0;
    while ((e = readdir(d)) && count < 3) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) count++;
    }
    closedir(d);
    return count == 0;
}

static int mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    strlcpy(tmp, path, sizeof(tmp));
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    return mkdir(tmp, 0755);
}

__attribute__((unused)) static int copy_recursive(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) != 0) return -1;
    
    if (S_ISDIR(st.st_mode)) {
        mkdir(dst, st.st_mode);
        DIR *d = opendir(src);
        if (!d) return -1;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char src_path[PATH_MAX], dst_path[PATH_MAX];
            snprintf(src_path, sizeof(src_path), "%s/%s", src, e->d_name);
            snprintf(dst_path, sizeof(dst_path), "%s/%s", dst, e->d_name);
            if (copy_recursive(src_path, dst_path) != 0) {
                closedir(d);
                return -1;
            }
        }
        closedir(d);
    } else {
        FILE *in = fopen(src, "rb");
        if (!in) return -1;
        FILE *out = fopen(dst, "wb");
        if (!out) { fclose(in); return -1; }
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
            fwrite(buf, 1, n, out);
        }
        fclose(in);
        fclose(out);
        chmod(dst, st.st_mode);
    }
    return 0;
}

static int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char sub[PATH_MAX];
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                rm_rf(sub);
            }
            closedir(d);
        }
        return rmdir(path);
    }
    return unlink(path);
}

static int copy_dir(const char *src, const char *dst) {
    // 先复制到临时目录，全部成功后再改名，避免留下残缺副本被下次直接挂载
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.bindfs-tmp", dst);
    rm_rf(tmp);

    char parent[PATH_MAX];
    strlcpy(parent, dst, sizeof(parent));
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        mkdir_p(parent);
    }

    // COPYFILE_ALL 保留权限/属主/xattr，NOFOLLOW 保留符号链接本身
    if (copyfile(src, tmp, NULL, COPYFILE_ALL | COPYFILE_RECURSIVE | COPYFILE_NOFOLLOW) != 0) {
        blog("copyfile %s -> %s failed: %s", src, tmp, strerror(errno));
        rm_rf(tmp);
        return -1;
    }
    if (access(dst, F_OK) == 0) rm_rf(dst);
    if (rename(tmp, dst) != 0) {
        blog("rename %s -> %s failed: %s", tmp, dst, strerror(errno));
        rm_rf(tmp);
        return -1;
    }
    return 0;
}

// ============================================================================
// 挂载检查和操作
// ============================================================================

static int is_bindfs_mounted(const char *path) {
    if (!path || !*path) return 0;
    char clean[PATH_MAX];
    strlcpy(clean, path, sizeof(clean));
    strip_trailing_slash(clean);
    
    struct statfs *mntbuf;
    int count = getmntinfo(&mntbuf, MNT_NOWAIT);
    if (count <= 0) return 0;
    
    for (int i = 0; i < count; i++) {
        char mnt_clean[PATH_MAX];
        strlcpy(mnt_clean, mntbuf[i].f_mntonname, sizeof(mnt_clean));
        strip_trailing_slash(mnt_clean);
        if (strcmp(mnt_clean, clean) == 0 && strcmp(mntbuf[i].f_fstypename, "bindfs") == 0) {
            return 1;
        }
    }
    return 0;
}

typedef struct { const char *source; const char *dest; } mount_args_t;

static int with_ucred(int (*action)(void *), void *ctx) {
    if (jbclient_root_steal_ucred == NULL) {
        blog("jbclient_root_steal_ucred not available");
        return 1;
    }
    uint64_t orgUcred = 0;
    if (jbclient_root_steal_ucred(0, &orgUcred) != 0) {
        blog("Failed to steal kernel ucred");
        return 1;
    }
    int ret = action(ctx);
    jbclient_root_steal_ucred(orgUcred, NULL);
    return ret;
}

static int do_mount_action(void *ctx) {
    mount_args_t *a = ctx;
    int ret = mount("bindfs", a->dest, MNT_RDONLY, (void *)a->source);
    if (ret != 0) blog("mount %s -> %s failed: %s", a->source, a->dest, strerror(errno));
    return ret;
}

static int do_unmount_action(void *ctx) {
    const char *path = ctx;
    int ret = unmount(path, MNT_FORCE);
    if (ret != 0) blog("unmount %s failed: %s", path, strerror(errno));
    return ret;
}

static int do_mount(const char *source, const char *dest) {
    mount_args_t args = { source, dest };
    return with_ucred(do_mount_action, &args);
}

static int do_unmount(const char *path) {
    return with_ucred(do_unmount_action, (void *)path);
}

// ============================================================================
// 处理单个路径
// ============================================================================

static int handle_one_path(const char *path_in, const char *mount_base, int copy_mode, int is_unmount) {
    char path_buf[PATH_MAX];
    strlcpy(path_buf, path_in, sizeof(path_buf));
    strip_trailing_slash(path_buf);
    strip_rootfs_prefix(path_buf);
    
    char real_path[PATH_MAX];
    if (!realpath(path_buf, real_path)) {
        printf("status: Failure\nLog: source path not found: %s\n", path_buf);
        return 1;
    }
    strip_trailing_slash(real_path);
    
    char dst[PATH_MAX];
    snprintf(dst, sizeof(dst), "%s%s", mount_base, real_path);
    strip_trailing_slash(dst);
    
    if (is_unmount) {
        printf("Will unmount \"%s\"\n", real_path);
        if (!is_bindfs_mounted(real_path)) {
            printf("status: Failure\nLog: not mounted: %s\n", real_path);
            return 1;
        }
        if (do_unmount(real_path) != 0) {
            printf("status: Failure\nLog: unmount failed\n");
            return 1;
        }
        printf("status: Success\n");
        return 0;
    }
    
    blog("Will mount \"%s\" -> \"%s\"", dst, real_path);
    
    if (is_bindfs_mounted(real_path)) {
        if (copy_mode != 1) {
            printf("status: Skipped\nLog: already mounted: %s\n", real_path);
            return 2;
        }
        do_unmount(real_path);
    }
    
    int need_copy = (copy_mode == 1);
    if (copy_mode == 0) {
        if (!is_dir(dst) || is_empty_dir(dst)) need_copy = 1;
    }
    
    if (need_copy) {
        blog("copying %s -> %s", real_path, dst);
        if (copy_dir(real_path, dst) != 0) {
            printf("status: Failure\nLog: copy failed\n");
            return 1;
        }
    } else if (copy_mode == 2) {
        mkdir_p(dst);
    }
    
    if (do_mount(dst, real_path) != 0) {
        printf("status: Failure\nLog: mount failed\n");
        return 1;
    }
    blog("mounted %s", real_path);
    printf("status: Success\n");
    return 0;
}

// ============================================================================
// 帮助信息
// ============================================================================

static void print_usage(void) {
    printf("Usage: mount_bindfs [OPTIONS...] [PATH...]\n"
           "\t-h\t\tPrint this help\n"
           "\t-l\t\tList folders that will be mounted on next jailbreak\n"
           "\t-s\t\tSet folders to automatically mount (overwrites previous)\n"
           "\t-s --add PATH\tAdd PATH to automatic mount list\n"
           "\t-s --del PATH\tRemove PATH from automatic mount list\n"
           "\t-u\t\tUnmount folders that have been mounted as bindfs\n"
           "\t--copy\t\tForce copy of all files\n"
           "\t--skip-copy\tSkip copy check\n"
           "\n"
           "Examples:\n"
           "\tmount_bindfs \"/System/Library/Fonts\"\n"
           "\tmount_bindfs \"/System/Library/Fonts\" \"/bin\"\n"
           "\tmount_bindfs --copy \"/System/Library/Fonts\"\n"
           "\tmount_bindfs -s \"/System/Library/Fonts\"\n"
           "\tmount_bindfs -s --add \"/bin\"\n"
           "\tmount_bindfs -s --del \"/bin\"\n"
           "\tmount_bindfs -u \"/System/Library/Fonts\"\n");
}

// ============================================================================
// 主函数
// ============================================================================

#define MAX_PATHS 256

int main(int argc, char *argv[]) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getuid() != 0 && geteuid() == 0) setuid(0);
    
    int copy_mode = 0;
    int is_auto = 0, is_unmount = 0, is_set = 0, is_list = 0, is_mount = 0;
    int is_prefs_mount = 0;
    int set_mode = 0;
    char *map_src = NULL, *map_dst = NULL;
    char *paths[MAX_PATHS];
    int path_count = 0;
    
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            print_usage();
            return 0;
        } else if (!strcmp(argv[i], "--copy")) {
            copy_mode = 1;
        } else if (!strcmp(argv[i], "--skip-copy")) {
            copy_mode = 2;
        } else if (!strcmp(argv[i], "--auto")) {
            is_auto = 1;
        } else if (!strcmp(argv[i], "--prefs")) {
            if (i + 1 < argc && !strcmp(argv[i+1], "mount")) {
                is_prefs_mount = 1;
                i++;
            }
        } else if (!strcmp(argv[i], "-u")) {
            is_unmount = 1;
        } else if (!strcmp(argv[i], "-s")) {
            is_set = 1;
        } else if (!strcmp(argv[i], "--add")) {
            set_mode = 1;
        } else if (!strcmp(argv[i], "--del")) {
            set_mode = 2;
        } else if (!strcmp(argv[i], "-l")) {
            is_list = 1;
        } else if (!strcmp(argv[i], "-m")) {
            is_mount = 1;
            if (i + 2 < argc) {
                map_src = strdup(argv[++i]);
                map_dst = strdup(argv[++i]);
                strip_trailing_slash(map_src);
                strip_trailing_slash(map_dst);
                strip_rootfs_prefix(map_src);
                strip_rootfs_prefix(map_dst);
            }
            break;
        } else if (argv[i][0] == '/') {
            if (path_count < MAX_PATHS) {
                char *p = strdup(argv[i]);
                strip_trailing_slash(p);
                strip_rootfs_prefix(p);
                paths[path_count++] = p;
            }
        } else {
            fprintf(stderr, "Error: invalid argument %s\n", argv[i]);
            return 2;
        }
    }
    
    CFMutableDictionaryRef prefs = (CFMutableDictionaryRef)load_prefs();
    if (!prefs) {
        prefs = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    
    // ---------- -l 列出路径 ----------
    if (is_list) {
        CFArrayRef arr = CFDictionaryGetValue(prefs, CFSTR("path"));
        if (!arr || CFArrayGetCount(arr) == 0) {
            printf("You have not set any folder for automatic mount.\n");
        } else {
            for (CFIndex i = 0; i < CFArrayGetCount(arr); i++) {
                CFStringRef s = CFArrayGetValueAtIndex(arr, i);
                char buf[PATH_MAX];
                CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
                printf("%s\n", buf);
            }
        }
        CFRelease(prefs);
        return 0;
    }
    
    // ---------- -s 设置路径 ----------
    if (is_set) {
        CFDictionarySetValue(prefs, CFSTR("Enable"), kCFBooleanTrue);
        if (!CFDictionaryContainsKey(prefs, CFSTR("root"))) {
            CFDictionarySetValue(prefs, CFSTR("root"), CFStringCreateWithCString(NULL, DEFAULT_MOUNT_BASE, kCFStringEncodingUTF8));
        }
        
        CFMutableArrayRef arr = (CFMutableArrayRef)CFDictionaryGetValue(prefs, CFSTR("path"));
        if (!arr) {
            arr = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        } else {
            arr = CFArrayCreateMutableCopy(NULL, 0, arr);
        }
        
        if (set_mode == 1) {
            for (int i = 0; i < path_count; i++) {
                CFStringRef s = CFStringCreateWithCString(NULL, paths[i], kCFStringEncodingUTF8);
                if (!CFArrayContainsValue(arr, CFRangeMake(0, CFArrayGetCount(arr)), s)) {
                    CFArrayAppendValue(arr, s);
                }
                CFRelease(s);
            }
        } else if (set_mode == 2) {
            for (int i = 0; i < path_count; i++) {
                CFStringRef s = CFStringCreateWithCString(NULL, paths[i], kCFStringEncodingUTF8);
                CFIndex idx = CFArrayGetFirstIndexOfValue(arr, CFRangeMake(0, CFArrayGetCount(arr)), s);
                if (idx != -1) CFArrayRemoveValueAtIndex(arr, idx);
                CFRelease(s);
            }
        } else {
            CFArrayRemoveAllValues(arr);
            for (int i = 0; i < path_count; i++) {
                CFStringRef s = CFStringCreateWithCString(NULL, paths[i], kCFStringEncodingUTF8);
                CFArrayAppendValue(arr, s);
                CFRelease(s);
            }
        }
        
        CFDictionarySetValue(prefs, CFSTR("path"), arr);
        int ok = save_prefs(prefs);
        printf("%s\n", ok ? "status: Success" : "status: Failure");
        if (ok) {
            printf("Automatic mount list:\n");
            for (CFIndex i = 0; i < CFArrayGetCount(arr); i++) {
                CFStringRef s = CFArrayGetValueAtIndex(arr, i);
                char buf[PATH_MAX];
                CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
                printf("%s\n", buf);
            }
        }
        CFRelease(arr);
        CFRelease(prefs);
        return ok ? 0 : 1;
    }
    
    // ---------- --auto ----------
    if (is_auto) {
        log_begin();
        blog("==== auto mount start (0.7.5) pid=%d ====", getpid());
        if (access(jbroot("/basebin/.safe_mode"), F_OK) == 0) { blog("safe mode, skip"); CFRelease(prefs); return 0; }
        if (access(rootfs("/var/mobile/.not_auto_mount"), F_OK) == 0) { blog(".not_auto_mount present, skip"); CFRelease(prefs); return 0; }
        
        CFBooleanRef enable = CFDictionaryGetValue(prefs, CFSTR("Enable"));
        if (enable && !CFBooleanGetValue(enable)) { blog("disabled, skip"); CFRelease(prefs); return 0; }
        
        CFArrayRef arr = CFDictionaryGetValue(prefs, CFSTR("path"));
        if (!arr || CFArrayGetCount(arr) == 0) { blog("no paths, skip"); CFRelease(prefs); return 0; }

        // 关键修复：越狱后的用户空间重启期间（菊花界面）不做任何事，
        // 等 SpringBoard 完全起来，再走和“立即挂载 + 重启桌面”一样的流程
        int sb_token = 0;
        int sb_token_ok = notify_register_check("com.apple.springboard.finishedstartup", &sb_token) == NOTIFY_STATUS_OK;
        if (sb_token_ok) { int c; notify_check(sb_token, &c); }
        blog("[=] waiting for SpringBoard (uptime now %.1fs)...", springboard_uptime());
        if (!wait_for_springboard_ready(sb_token, sb_token_ok, 300)) {
            blog("[!] SpringBoard not ready after 300s, give up auto mount");
            if (sb_token_ok) notify_cancel(sb_token);
            CFRelease(prefs);
            return 0;
        }
        if (sb_token_ok) notify_cancel(sb_token);
        // 再多等 3 秒，让开机阶段的服务稳定下来
        sleep(3);
        
        for (CFIndex i = 0; i < CFArrayGetCount(arr) && path_count < MAX_PATHS; i++) {
            CFStringRef s = CFArrayGetValueAtIndex(arr, i);
            char buf[PATH_MAX];
            CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
            paths[path_count++] = strdup(buf);
        }
        is_mount = 1;
    }
    
    // ---------- --prefs mount ----------
    if (is_prefs_mount) {
        CFArrayRef arr = CFDictionaryGetValue(prefs, CFSTR("path"));
        if (!arr || CFArrayGetCount(arr) == 0) {
            printf("No paths configured.\n");
            CFRelease(prefs);
            return 0;
        }
        for (CFIndex i = 0; i < CFArrayGetCount(arr) && path_count < MAX_PATHS; i++) {
            CFStringRef s = CFArrayGetValueAtIndex(arr, i);
            char buf[PATH_MAX];
            CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
            paths[path_count++] = strdup(buf);
        }
        is_mount = 1;
    }
    
    if (!is_mount && !is_unmount) {
        if (path_count) {
            is_mount = 1;
        } else {
            print_usage();
            CFRelease(prefs);
            return 1;
        }
    }
    
    if (!path_count && !map_src) {
        print_usage();
        CFRelease(prefs);
        return 1;
    }
    
    // ---------- 计算挂载基路径 ----------
    char mount_base[PATH_MAX];
    CFStringRef root_cf = CFDictionaryGetValue(prefs, CFSTR("root"));
    char root_buf[PATH_MAX];
    strlcpy(root_buf, DEFAULT_MOUNT_BASE, sizeof(root_buf));
    if (root_cf) CFStringGetCString(root_cf, root_buf, sizeof(root_buf), kCFStringEncodingUTF8);
    
    if (strcmp(root_buf, ".jbroot") == 0) {
        strlcpy(mount_base, jbroot("/"), sizeof(mount_base));
    } else if (strncmp(root_buf, ".jbroot/", 8) == 0) {
        strlcpy(mount_base, jbroot(root_buf + 7), sizeof(mount_base));
    } else if (root_buf[0] == '/') {
        strlcpy(mount_base, root_buf, sizeof(mount_base));
    } else {
        strlcpy(mount_base, jbroot(root_buf), sizeof(mount_base));
    }
    strip_trailing_slash(mount_base);
    
    // 挂载根为 .jbroot 时，.bindfs 会变成指向 jbroot 自己的链接（死循环），这种情况不建链接
    {
        char jbr[PATH_MAX];
        strlcpy(jbr, jbroot("/"), sizeof(jbr));
        strip_trailing_slash(jbr);
        unlink(jbroot("/.bindfs"));
        if (strcmp(jbr, mount_base) != 0) {
            symlink(mount_base, jbroot("/.bindfs"));
        } else {
            blog("mount root is jbroot itself, skip .bindfs symlink");
        }
    }
    
    // ---------- -m 指定一对一映射 ----------
    if (is_mount && map_src && map_dst) {
        printf("Will mount \"%s\" -> \"%s\"\n", map_src, map_dst);
        if (copy_mode != 2) {
            if (copy_dir(map_src, map_dst) != 0) {
                printf("status: Failure\nLog: copy failed\n");
                CFRelease(prefs);
                return 1;
            }
        } else {
            mkdir_p(map_dst);
        }
        if (do_mount(map_src, map_dst) != 0) {
            printf("status: Failure\nLog: mount failed\n");
            CFRelease(prefs);
            return 1;
        }
        printf("status: Success\n");
        CFRelease(prefs);
        free(map_src);
        free(map_dst);
        return 0;
    }
    
    // ---------- 逐个处理（不再多线程：ucred 是整个进程共用的，并发 steal/restore 会互相覆盖）----------
    int exit_status = 0;
    int mounted_count = 0;
    for (int i = 0; i < path_count; i++) {
        int r = handle_one_path(paths[i], mount_base, copy_mode, is_unmount);
        if (r == 0) mounted_count++;
        else if (r != 2) exit_status = 1;
        free(paths[i]);
    }
    if (is_auto) blog("[=] done: mounted=%d status=%d", mounted_count, exit_status);
    
    // 自动模式：至少有一个真正新挂载才生效
    if (is_auto && mounted_count > 0) {
        // 读取延时（number 格式）
        CFNumberRef sleep_cf = CFDictionaryGetValue(prefs, CFSTR("sleep"));
        float sleep_sec = 0;
        if (sleep_cf && CFGetTypeID(sleep_cf) == CFNumberGetTypeID()) {
            CFNumberGetValue(sleep_cf, kCFNumberFloatType, &sleep_sec);
        }
        if (sleep_sec > 0) {
            blog("[=] Sleep %.1f seconds...", sleep_sec);
            usleep((useconds_t)(sleep_sec * 1000000));
        }
        
        CFNumberRef reboot_cf = CFDictionaryGetValue(prefs, CFSTR("reboot"));
        int mode = 1;
        if (reboot_cf && CFGetTypeID(reboot_cf) == CFNumberGetTypeID()) {
            CFNumberGetValue(reboot_cf, kCFNumberIntType, &mode);
        }
        
        if (mode != 2) {
            // 防循环：距上次自动重启用户空间不到 10 分钟就不再重启
            time_t now = time(NULL), last = 0;
            FILE *lf = fopen(jbroot(LAST_REBOOT_PATH), "r");
            if (lf) { long v = 0; if (fscanf(lf, "%ld", &v) == 1) last = (time_t)v; fclose(lf); }
            if (last && now - last >= 0 && now - last < 600) {
                blog("[!] userspace reboot %lds ago, fall back to restart desktop to avoid loop", (long)(now - last));
                mode = 2;
            } else {
                lf = fopen(jbroot(LAST_REBOOT_PATH), "w");
                if (lf) { fprintf(lf, "%ld\n", (long)now); fclose(lf); }
            }
        }
        
        if (mode == 2) {
            blog("[=] Restart desktop...");
            run_cmd(jbroot("/usr/bin/killall"), "-9", "cfprefsd");
            run_cmd(jbroot("/usr/bin/killall"), "-9", "backboardd");
        } else {
            blog("[=] Reboot userspace...");
            execl(jbroot("/usr/bin/launchctl"), "launchctl", "reboot", "userspace", (char *)NULL);
            perror("execl launchctl failed");
        }
    }
    
    CFRelease(prefs);
    return exit_status;
}
