/* Bounded 64 KiB diagnostic logger with single .1 rotation for MPC MCU Bridge.
 * Zero per-MIDI-event logging unless verbose mode is explicitly enabled.
 */
#ifndef MPCLEARN_MCU_BRIDGE_LOG_H
#define MPCLEARN_MCU_BRIDGE_LOG_H

#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MCU_BRIDGE_LOG_MAX_BYTES 65536u
#define MCU_BRIDGE_LOG_PATH_MAX  512u

typedef struct {
    char path[MCU_BRIDGE_LOG_PATH_MAX];
    char backup_path[MCU_BRIDGE_LOG_PATH_MAX + 4u];
    int has_file;
    int echo_stderr;
    int verbose;
} McuBridgeLogger;

static inline int mcu_bridge_log_init(McuBridgeLogger *log,
                                      const char *path,
                                      int echo_stderr,
                                      int verbose) {
    if (!log) {
        return 0;
    }
    memset(log, 0, sizeof(*log));
    log->echo_stderr = echo_stderr;
    log->verbose     = verbose;
    if (path && path[0] != '\0') {
        size_t n = strlen(path);
        if (n >= MCU_BRIDGE_LOG_PATH_MAX) {
            return 0;
        }
        memcpy(log->path, path, n + 1u);
        snprintf(log->backup_path, sizeof(log->backup_path), "%s.1", log->path);
        log->has_file = 1;
    }
    return 1;
}

static inline void mcu_bridge_log_write_raw(McuBridgeLogger *log, const char *line, size_t len) {
    if (!log || !line || len == 0u) {
        return;
    }
    if (log->echo_stderr || !log->has_file) {
        (void)write(STDERR_FILENO, line, len);
    }
    if (!log->has_file) {
        return;
    }
    if (len > MCU_BRIDGE_LOG_MAX_BYTES) {
        len = MCU_BRIDGE_LOG_MAX_BYTES;
    }
    struct stat st;
    if (stat(log->path, &st) == 0 && st.st_size >= 0) {
        if ((uint64_t)st.st_size + (uint64_t)len > (uint64_t)MCU_BRIDGE_LOG_MAX_BYTES) {
            (void)rename(log->path, log->backup_path);
        }
    }
    int fd = open(log->path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        (void)write(fd, line, len);
        (void)close(fd);
    }
}

static inline void mcu_bridge_logf(McuBridgeLogger *log, const char *fmt, ...) {
    if (!log || !fmt) {
        return;
    }
    char msg[768];
    va_list ap;
    va_start(ap, fmt);
    int msg_len = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (msg_len < 0) {
        return;
    }
    if ((size_t)msg_len >= sizeof(msg)) {
        msg_len = (int)(sizeof(msg) - 1u);
    }

    time_t now = time(NULL);
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    (void)gmtime_r(&now, &tmv);

    char line[896];
    int total = snprintf(line, sizeof(line),
                         "%04d-%02d-%02dT%02d:%02d:%02dZ %s\n",
                         tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                         tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msg);
    if (total > 0) {
        size_t out_len = (size_t)total < sizeof(line) ? (size_t)total : (sizeof(line) - 1u);
        mcu_bridge_log_write_raw(log, line, out_len);
    }
}

/* Self-test helper verifying strict 64 KiB cap and .1 backup rotation. */
static inline int mcu_bridge_log_self_test(const char *tmp_template_dir) {
    char path[MCU_BRIDGE_LOG_PATH_MAX];
    snprintf(path, sizeof(path), "%s/mpc-mcu-log-test-XXXXXX",
             (tmp_template_dir && tmp_template_dir[0]) ? tmp_template_dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) {
        return 0;
    }
    close(fd);

    McuBridgeLogger logger;
    if (!mcu_bridge_log_init(&logger, path, 0, 0)) {
        unlink(path);
        return 0;
    }
    char chunk[512];
    memset(chunk, 'A', sizeof(chunk) - 1u);
    chunk[sizeof(chunk) - 1u] = '\0';

    /* Write ~90 KiB across 200 entries -> must rotate once and stay <= 64 KiB. */
    for (unsigned i = 0u; i < 200u; i++) {
        mcu_bridge_logf(&logger, "entry=%u payload=%s", i, chunk);
    }

    struct stat st_cur, st_bak;
    int ok = (stat(logger.path, &st_cur) == 0 &&
              st_cur.st_size > 0 &&
              (uint64_t)st_cur.st_size <= MCU_BRIDGE_LOG_MAX_BYTES &&
              stat(logger.backup_path, &st_bak) == 0 &&
              st_bak.st_size > 0 &&
              (uint64_t)st_bak.st_size <= MCU_BRIDGE_LOG_MAX_BYTES);

    unlink(logger.path);
    unlink(logger.backup_path);
    return ok;
}

/* Atomically writes pid to <pid_path>.tmp and renames onto <pid_path>. */
static inline int mcu_bridge_pidfile_write(const char *pid_path, int pid) {
    if (!pid_path || !pid_path[0] || pid <= 0) {
        return 0;
    }
    char tmp_path[MCU_BRIDGE_LOG_PATH_MAX + 16u];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", pid_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        return 0;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return 0;
    }
    char buf[32];
    int blen = snprintf(buf, sizeof(buf), "%d\n", pid);
    int ok = (blen > 0 && write(fd, buf, (size_t)blen) == (ssize_t)blen);
    if (close(fd) != 0) {
        ok = 0;
    }
    if (!ok) {
        (void)unlink(tmp_path);
        return 0;
    }
    if (rename(tmp_path, pid_path) != 0) {
        (void)unlink(tmp_path);
        return 0;
    }
    return 1;
}

/* Unlinks <pid_path> only if its recorded integer PID equals pid. */
static inline int mcu_bridge_pidfile_remove_if_self(const char *pid_path, int pid) {
    if (!pid_path || !pid_path[0] || pid <= 0) {
        return 0;
    }
    int fd = open(pid_path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    char buf[64];
    ssize_t got = read(fd, buf, sizeof(buf) - 1u);
    (void)close(fd);
    if (got <= 0) {
        return 0;
    }
    buf[got] = '\0';
    char *endp = NULL;
    long val = strtol(buf, &endp, 10);
    if (endp == buf || val != (long)pid) {
        return 0;
    }
    return unlink(pid_path) == 0;
}

static inline int mcu_bridge_pidfile_self_test(const char *tmp_template_dir) {
    char path[MCU_BRIDGE_LOG_PATH_MAX];
    snprintf(path, sizeof(path), "%s/mpc-mcu-pid-test-XXXXXX",
             (tmp_template_dir && tmp_template_dir[0]) ? tmp_template_dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) {
        return 0;
    }
    close(fd);
    (void)unlink(path);

    if (!mcu_bridge_pidfile_write(path, 42424)) {
        (void)unlink(path);
        return 0;
    }
    /* Mismatched PID must NOT unlink pidfile. */
    if (mcu_bridge_pidfile_remove_if_self(path, 99999)) {
        (void)unlink(path);
        return 0;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) {
        (void)unlink(path);
        return 0;
    }
    /* Matching PID must unlink pidfile cleanly. */
    if (!mcu_bridge_pidfile_remove_if_self(path, 42424) || stat(path, &st) == 0) {
        (void)unlink(path);
        return 0;
    }
    return 1;
}

#endif /* MPCLEARN_MCU_BRIDGE_LOG_H */
