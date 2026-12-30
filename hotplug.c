/*
 * hotplug.c
 *
 * Parallel Nwipe Manager with Hot-Plug Auto-Wipe for ShredOS
 * Uses ncurses with nwipe's classic blue/white TUI theme and Linux
 * NETLINK_KOBJECT_UEVENT sockets for zero-dependency hot-plug detection.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <mntent.h>
#include <ncurses.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <scsi/sg.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include "pdf_share.h"

#define APP_TITLE "ShredOS Parallel Nwipe Manager V1.1"
#define MAX_DRIVES 128
#define MAX_CMDLINE 4096
#define POLL_INTERVAL_SEC 1

/* High-contrast nwipe color pairs */
#define CP_DEFAULT   1  /* White on Blue (main canvas & box borders) */
#define CP_HEADER    2  /* Blue on White (single top title & 2-line bottom footer) */
#define CP_HIGHLIGHT 3  /* Black on White (selected menu row, high contrast) */
#define CP_ACTIVE    4  /* Bold Yellow on Blue (active wiping status & values) */
#define CP_DONE      5  /* Black on Green (high-contrast [DONE] badge) */
#define CP_ERROR     6  /* White on Red (high-contrast [ERROR] / warning badge) */

#define FONT_TOGGLE_SCRIPT "/usr/bin/shredos_toggle_font_size.sh"

static bool has_font_script = false;
static void toggle_font_size(void);

typedef enum {
    STATE_UNUSED = 0,
    STATE_STARTING,
    STATE_INIT_PRNG,
    STATE_WIPING,
    STATE_COMPLETED,
    STATE_FAILED
} DriveState;

typedef struct {
    char dev_path[64];      /* e.g. /dev/sda */
    char by_path[256];      /* e.g. pci-0000:00:17.0-ata-1 */
    char dev_name[32];      /* e.g. sda */
    char size[32];          /* e.g. 4.3 GB */
    char model[128];        /* e.g. ST34342A */
    char serial[128];       /* e.g. VGD88464 */
    char info[256];         /* Formatted TUI column: Size, Model / Serial */
    char progress[256];     /* Latest parsed nwipe progress line */
    char log_path[PATH_MAX + 64];     /* Per-drive log file path */
    pid_t pid;
    DriveState state;
    int exit_code;
    int info_refresh_tries; /* Re-check ATA IDENTIFY briefly after hot-plug */
} DriveSlot;

typedef struct {
    const char *value;
    const char *desc;
} MenuOption;

/* Global configuration */
static char opt_method[64]   = "";
static char opt_prng[64]     = "";
static char opt_verify[64]   = "";
static char opt_blanking[16] = ""; /* "yes", "no", or "" */
static bool opt_force        = false;
static bool opt_autonuke     = false;
static bool opt_notui        = false;
static bool show_by_path     = false;
static char extra_args[16][64];
static int extra_arg_count = 0;

static char log_dir[PATH_MAX];
static PdfShareCtx pdf_ctx;
static DriveSlot drives[MAX_DRIVES];
static pthread_mutex_t drives_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_http_sock = -1;
static char protected_disks[32][32];
static int protected_count = 0;
static volatile sig_atomic_t keep_running = 1;

/* Forward declarations for HTTP status server */
static int open_http_status_socket(uint16_t port);
static void service_http_status(int listen_fd);

/* ============================================================================
 * Signal Handling & Cleanup
 * ============================================================================ */
static void handle_sigint(int sig) {
    (void)sig;
    keep_running = 0;
}

static bool is_exit_key(int ch) {
    if (ch == 3) { /* Ctrl+C (ASCII ETX) */
        keep_running = 0;
        return true;
    }
    return false;
}

static void terminate_all_wipes(void) {
    int active = 0;
    for (int i = 0; i < MAX_DRIVES; i++) {
        if (drives[i].state == STATE_STARTING ||
            drives[i].state == STATE_INIT_PRNG ||
            drives[i].state == STATE_WIPING) {
            if (drives[i].pid > 0) {
                kill(drives[i].pid, SIGTERM);
                active++;
            }
        }
    }

    if (active == 0) return;

    for (int attempt = 0; attempt < 20; attempt++) {
        int remaining = 0;
        for (int i = 0; i < MAX_DRIVES; i++) {
            if (drives[i].state == STATE_STARTING ||
                drives[i].state == STATE_INIT_PRNG ||
                drives[i].state == STATE_WIPING) {
                int status = 0;
                pid_t r = waitpid(drives[i].pid, &status, WNOHANG);
                if (r == 0) {
                    remaining++;
                } else {
                    drives[i].state = STATE_FAILED;
                }
            }
        }
        if (remaining == 0) return;
        usleep(100000);
    }

    for (int i = 0; i < MAX_DRIVES; i++) {
        if (drives[i].state == STATE_STARTING ||
            drives[i].state == STATE_INIT_PRNG ||
            drives[i].state == STATE_WIPING) {
            if (drives[i].pid > 0) {
                kill(drives[i].pid, SIGKILL);
                waitpid(drives[i].pid, NULL, 0);
                drives[i].state = STATE_FAILED;
            }
        }
    }
}

static void init_colors_nwipe(void) {
    start_color();
    use_default_colors();
    init_pair(CP_DEFAULT,   COLOR_WHITE,  COLOR_BLUE);
    init_pair(CP_HEADER,    COLOR_BLUE,   COLOR_WHITE);
    init_pair(CP_HIGHLIGHT, COLOR_BLACK,  COLOR_WHITE);
    init_pair(CP_ACTIVE,    COLOR_YELLOW, COLOR_BLUE);
    init_pair(CP_DONE,      COLOR_BLACK,  COLOR_GREEN);
    init_pair(CP_ERROR,     COLOR_WHITE,  COLOR_RED);
}

/* ============================================================================
 * Option Parsing (Kernel Command Line & CLI Arguments)
 * ============================================================================ */
static void parse_single_token(const char *tok, const char *next_tok, int *consumed_next) {
    *consumed_next = 0;
    if (strcmp(tok, "--force") == 0 || strcmp(tok, "-f") == 0) {
        opt_force = true;
    } else if (strcmp(tok, "--autonuke") == 0) {
        opt_autonuke = true;
    } else if (strcmp(tok, "--notui") == 0) {
        opt_notui = true;
    } else if (strncmp(tok, "--method=", 9) == 0) {
        snprintf(opt_method, sizeof(opt_method), "%s", tok + 9);
    } else if ((strcmp(tok, "--method") == 0 || strcmp(tok, "-m") == 0) && next_tok) {
        snprintf(opt_method, sizeof(opt_method), "%s", next_tok);
        *consumed_next = 1;
    } else if (strncmp(tok, "--prng=", 7) == 0) {
        snprintf(opt_prng, sizeof(opt_prng), "%s", tok + 7);
    } else if (strncmp(tok, "--PRNG-type=", 12) == 0) {
        snprintf(opt_prng, sizeof(opt_prng), "%s", tok + 12);
    } else if ((strcmp(tok, "--prng") == 0 || strcmp(tok, "--PRNG-type") == 0 || strcmp(tok, "-p") == 0) && next_tok) {
        snprintf(opt_prng, sizeof(opt_prng), "%s", next_tok);
        *consumed_next = 1;
    } else if (strncmp(tok, "--verify=", 9) == 0) {
        snprintf(opt_verify, sizeof(opt_verify), "%s", tok + 9);
    } else if ((strcmp(tok, "--verify") == 0 || strcmp(tok, "-v") == 0) && next_tok) {
        snprintf(opt_verify, sizeof(opt_verify), "%s", next_tok);
        *consumed_next = 1;
    } else if (strncmp(tok, "--blanking=", 11) == 0) {
        const char *val = tok + 11;
        if (strcasecmp(val, "off") == 0 || strcasecmp(val, "no") == 0 || strcmp(val, "0") == 0) {
            strcpy(opt_blanking, "no");
        } else {
            strcpy(opt_blanking, "yes");
        }
    } else if (strcmp(tok, "--noblank") == 0) {
        strcpy(opt_blanking, "no");
    } else if (strcmp(tok, "--blanking") == 0) {
        if (next_tok && next_tok[0] != '-') {
            if (strcasecmp(next_tok, "off") == 0 || strcasecmp(next_tok, "no") == 0 || strcmp(next_tok, "0") == 0) {
                strcpy(opt_blanking, "no");
            } else {
                strcpy(opt_blanking, "yes");
            }
            *consumed_next = 1;
        } else {
            strcpy(opt_blanking, "yes");
        }
    } else if (extra_arg_count < 16) {
        snprintf(extra_args[extra_arg_count++], 64, "%s", tok);
    }
}

static void parse_kernel_cmdline(void) {
    FILE *fp = fopen("/proc/cmdline", "r");
    if (!fp) return;

    char line[MAX_CMDLINE];
    if (!fgets(line, sizeof(line), fp)) {
        fclose(fp);
        return;
    }
    fclose(fp);

    char *p = strstr(line, "hotplug_options=");
    if (!p) return;
    p += strlen("hotplug_options=");

    char extracted[1024] = {0};
    if (*p == '"') {
        p++;
        char *end = strchr(p, '"');
        if (end) {
            size_t len = (size_t)(end - p);
            if (len >= sizeof(extracted)) len = sizeof(extracted) - 1;
            strncpy(extracted, p, len);
        }
    } else {
        size_t i = 0;
        while (*p && !isspace((unsigned char)*p) && i < sizeof(extracted) - 1) {
            extracted[i++] = *p++;
        }
    }

    char *tokens[64];
    int count = 0;
    char *tok = strtok(extracted, " \t\r\n");
    while (tok && count < 64) {
        tokens[count++] = tok;
        tok = strtok(NULL, " \t\r\n");
    }

    for (int i = 0; i < count; i++) {
        int consumed = 0;
        parse_single_token(tokens[i], (i + 1 < count) ? tokens[i + 1] : NULL, &consumed);
        i += consumed;
    }
}

/* ============================================================================
 * Block Device, Mount & Protected Disk Detection
 * ============================================================================ */
static void normalize_base_disk(const char *dev, char *base, size_t base_sz) {
    const char *slash = strrchr(dev, '/');
    snprintf(base, base_sz, "%s", slash ? slash + 1 : dev);

    size_t len = strlen(base);
    if (strncmp(base, "nvme", 4) == 0 || strncmp(base, "mmcblk", 6) == 0) {
        char *p_part = strrchr(base, 'p');
        if (p_part && isdigit((unsigned char)*(p_part + 1))) {
            *p_part = '\0';
        }
    } else {
        while (len > 0 && isdigit((unsigned char)base[len - 1])) {
            base[--len] = '\0';
        }
    }
}

static void add_protected_disk(const char *dev) {
    char base[32];
    normalize_base_disk(dev, base, sizeof(base));

    if (base[0] == '\0') return;
    for (int i = 0; i < protected_count; i++) {
        if (strcmp(protected_disks[i], base) == 0) return;
    }
    if (protected_count < 32) {
        snprintf(protected_disks[protected_count++], 32, "%s", base);
    }
}

static void detect_protected_disks(void) {
    FILE *fp = setmntent("/proc/mounts", "r");
    if (fp) {
        struct mntent *ent;
        while ((ent = getmntent(fp)) != NULL) {
            if (strcmp(ent->mnt_dir, "/") == 0 ||
                strcmp(ent->mnt_dir, "/boot") == 0 ||
                strcmp(ent->mnt_dir, "/mnt/boot") == 0) {
                if (strncmp(ent->mnt_fsname, "/dev/", 5) == 0) {
                    add_protected_disk(ent->mnt_fsname);
                }
            }
        }
        endmntent(fp);
    }

    DIR *d = opendir("/dev/disk/by-label");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcasestr(de->d_name, "shredos") != NULL) {
                char link_path[300], target[256];
                snprintf(link_path, sizeof(link_path), "/dev/disk/by-label/%s", de->d_name);
                ssize_t r = readlink(link_path, target, sizeof(target) - 1);
                if (r > 0) {
                    target[r] = '\0';
                    add_protected_disk(target);
                }
            }
        }
        closedir(d);
    }
}

static bool is_protected_disk(const char *dev_name) {
    for (int i = 0; i < protected_count; i++) {
        if (strcmp(protected_disks[i], dev_name) == 0) return true;
    }
    return false;
}

static bool is_disk_mounted(const char *dev_name) {
    FILE *fp = setmntent("/proc/mounts", "r");
    if (!fp) return false;

    bool mounted = false;
    struct mntent *ent;
    while ((ent = getmntent(fp)) != NULL) {
        if (strncmp(ent->mnt_fsname, "/dev/", 5) == 0) {
            char base[32];
            normalize_base_disk(ent->mnt_fsname, base, sizeof(base));
            if (strcmp(base, dev_name) == 0) {
                mounted = true;
                break;
            }
        }
    }
    endmntent(fp);
    return mounted;
}

static bool is_whole_disk_name(const char *name) {
    if (strncmp(name, "loop", 4) == 0 || strncmp(name, "ram", 3) == 0 ||
        strncmp(name, "sr", 2) == 0 || strncmp(name, "zram", 4) == 0 ||
        strncmp(name, "dm-", 3) == 0 || strncmp(name, "md", 2) == 0) {
        return false;
    }
    char sys_path[128];
    snprintf(sys_path, sizeof(sys_path), "/sys/block/%s", name);
    struct stat st;
    return (stat(sys_path, &st) == 0 && S_ISDIR(st.st_mode));
}

static void read_sysfs_str(const char *path, char *out, size_t out_sz) {
    out[0] = '\0';
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    if (fgets(out, (int)out_sz, fp)) {
        size_t l = strlen(out);
        while (l > 0 && isspace((unsigned char)out[l - 1])) {
            out[--l] = '\0';
        }
        /* Strip leading whitespace (e.g. padded SCSI/SATA model or serial strings) */
        char *start = out;
        while (*start && isspace((unsigned char)*start)) {
            start++;
        }
        if (start != out) {
            memmove(out, start, strlen(start) + 1);
        }
    }
    fclose(fp);
}

static bool parse_ata_identify_buffer(const unsigned char data[512],
                                      char *model_out, size_t model_sz,
                                      char *serial_out, size_t serial_sz) {
    /* Verify valid ATA IDENTIFY response (not all zeros/0xFF) */
    bool has_data = false;
    for (int i = 20; i < 94; i++) {
        if (data[i] != 0x00 && data[i] != 0xFF) {
            has_data = true;
            break;
        }
    }
    if (!has_data) return false;

    /* Words 10..19 (bytes 20..39): Serial Number (20 ASCII chars, byte-swapped per word) */
    if (serial_out && serial_sz > 0) {
        char raw_sn[21] = {0};
        for (int i = 0; i < 10; i++) {
            raw_sn[i * 2]     = (char)data[20 + i * 2 + 1];
            raw_sn[i * 2 + 1] = (char)data[20 + i * 2];
        }
        char *s = raw_sn;
        while (*s && isspace((unsigned char)*s)) s++;
        size_t l = strlen(s);
        while (l > 0 && isspace((unsigned char)s[l - 1])) s[--l] = 0;
        snprintf(serial_out, serial_sz, "%s", s);
    }

    /* Words 27..46 (bytes 54..93): Model Number (40 ASCII chars, byte-swapped per word) */
    if (model_out && model_sz > 0) {
        char raw_md[41] = {0};
        for (int i = 0; i < 20; i++) {
            raw_md[i * 2]     = (char)data[54 + i * 2 + 1];
            raw_md[i * 2 + 1] = (char)data[54 + i * 2];
        }
        char *m = raw_md;
        while (*m && isspace((unsigned char)*m)) m++;
        size_t l = strlen(m);
        while (l > 0 && isspace((unsigned char)m[l - 1])) m[--l] = 0;
        snprintf(model_out, model_sz, "%s", m);
    }

    return true;
}

static bool sg_ata_identify_try(int fd, bool use_12byte,
                                char *model_out, size_t model_sz,
                                char *serial_out, size_t serial_sz) {
    unsigned char cdb16[16] = {0};
    unsigned char cdb12[12] = {0};
    unsigned char data[512] = {0};
    unsigned char sense[32] = {0};

    sg_io_hdr_t io_hdr;
    memset(&io_hdr, 0, sizeof(io_hdr));
    io_hdr.interface_id = 'S';
    io_hdr.mx_sb_len = sizeof(sense);
    io_hdr.dxfer_direction = SG_DXFER_FROM_DEV;
    io_hdr.dxfer_len = sizeof(data);
    io_hdr.dxferp = data;
    io_hdr.sbp = sense;
    io_hdr.timeout = 500;

    if (!use_12byte) {
        /* SCSI ATA PASS-THROUGH (16) for ATA IDENTIFY DEVICE (0xEC) */
        cdb16[0] = 0x85;        /* ATA PASS-THROUGH (16) */
        cdb16[1] = (4 << 1);    /* Protocol: PIO Data-In (4) */
        cdb16[2] = 0x0e;        /* T_DIR=1 (from dev), BYT_BLOK=1, T_LENGTH=2 (sector count) */
        cdb16[6] = 1;           /* Sector count = 1 (512 bytes) */
        cdb16[14] = 0xEC;       /* ATA Command: IDENTIFY DEVICE */
        io_hdr.cmd_len = sizeof(cdb16);
        io_hdr.cmdp = cdb16;
    } else {
        /* SCSI ATA PASS-THROUGH (12) for older USB-IDE/SATA bridges (JMicron, Sunplus, etc.) */
        cdb12[0] = 0xA1;        /* ATA PASS-THROUGH (12) */
        cdb12[1] = (4 << 1);    /* Protocol: PIO Data-In (4) */
        cdb12[2] = 0x0e;        /* T_DIR=1 (from dev), BYT_BLOK=1, T_LENGTH=2 (sector count) */
        cdb12[4] = 1;           /* Sector count = 1 (512 bytes) */
        cdb12[9] = 0xEC;        /* ATA Command: IDENTIFY DEVICE */
        io_hdr.cmd_len = sizeof(cdb12);
        io_hdr.cmdp = cdb12;
    }

    if (ioctl(fd, SG_IO, &io_hdr) == 0 &&
        (io_hdr.status == 0 || io_hdr.status == 2 /* CHECK_CONDITION with ATA descriptor */)) {
        return parse_ata_identify_buffer(data, model_out, model_sz, serial_out, serial_sz);
    }
    return false;
}

static bool get_ata_identify_strings(const char *dev_name,
                                     char *model_out, size_t model_sz,
                                     char *serial_out, size_t serial_sz) {
    char dev_path[64];
    snprintf(dev_path, sizeof(dev_path), "/dev/%s", dev_name);

    int fd = open(dev_path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return false;

    bool ok = false;
    /* Retry up to 4 times: freshly hot-plugged USB bridges often return Unit Attention
     * (Sense Key 0x06) or Not Ready (0x02) on initial SG_IO calls after bus reset.
     * Try both 16-byte (0x85) and 12-byte (0xA1) SAT pass-through opcodes. */
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (attempt > 0) {
            usleep(100000);
        }
        if (sg_ata_identify_try(fd, false, model_out, model_sz, serial_out, serial_sz)) {
            ok = true;
            break;
        }
        if (sg_ata_identify_try(fd, true, model_out, model_sz, serial_out, serial_sz)) {
            ok = true;
            break;
        }
    }

    close(fd);
    return ok;
}

static void get_drive_serial(const char *dev_name, char *serial, size_t serial_sz, bool allow_sg_io) {
    char path[256];
    serial[0] = 0;

    /* 1. For sd* devices (SATA/SAS/USB), query ATA IDENTIFY DEVICE directly first so we
     *    get the real drive serial rather than a USB bridge's own serial number.
     *    Skip SG_IO when allow_sg_io is false (e.g. 0-sector / empty USB bridge). */
    if (allow_sg_io && strncmp(dev_name, "sd", 2) == 0) {
        if (get_ata_identify_strings(dev_name, NULL, 0, serial, serial_sz) && serial[0] != 0) {
            return;
        }
    }

    /* 2. Standard sysfs device/serial (NVMe, native SATA/AHCI in modern kernels, virtio) */
    snprintf(path, sizeof(path), "/sys/block/%s/device/serial", dev_name);
    read_sysfs_str(path, serial, serial_sz);
    if (serial[0] != 0) return;

    /* 3. Direct block serial attribute (e.g. virtio-blk) */
    snprintf(path, sizeof(path), "/sys/block/%s/serial", dev_name);
    read_sysfs_str(path, serial, serial_sz);
    if (serial[0] != 0) return;

    /* 4. Fallback to /dev/disk/by-id symlinks with bus priority (ata- > nvme- > usb- > scsi-)
     *    so an ATA symlink always beats a USB bridge serial symlink. */
    DIR *d = opendir("/dev/disk/by-id");
    if (d) {
        struct dirent *de;
        char best_serial[128] = "";
        int best_priority = 99;

        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            if (strstr(de->d_name, "-part") != NULL) continue;
            if (strncmp(de->d_name, "wwn-", 4) == 0 ||
                strncmp(de->d_name, "nvme-eui.", 9) == 0) {
                continue;
            }

            char link_path[320];
            char resolved[PATH_MAX];
            snprintf(link_path, sizeof(link_path), "/dev/disk/by-id/%s", de->d_name);
            if (realpath(link_path, resolved) != NULL) {
                const char *base = strrchr(resolved, '/');
                base = base ? base + 1 : resolved;
                if (strcmp(base, dev_name) == 0) {
                    int prio = 50;
                    if (strncmp(de->d_name, "ata-", 4) == 0) prio = 1;
                    else if (strncmp(de->d_name, "nvme-", 5) == 0) prio = 2;
                    else if (strncmp(de->d_name, "usb-", 4) == 0) prio = 3;
                    else if (strncmp(de->d_name, "scsi-", 5) == 0) prio = 4;

                    if (prio < best_priority) {
                        const char *underscore = strrchr(de->d_name, '_');
                        if (underscore && *(underscore + 1) != 0) {
                            char tmp[128];
                            snprintf(tmp, sizeof(tmp), "%s", underscore + 1);
                            char *lun = strstr(tmp, "-0:");
                            if (!lun) lun = strchr(tmp, ':');
                            if (lun) *lun = 0;
                            if (tmp[0] != 0) {
                                snprintf(best_serial, sizeof(best_serial), "%s", tmp);
                                best_priority = prio;
                            }
                        }
                    }
                }
            }
        }
        closedir(d);

        if (best_serial[0] != 0) {
            snprintf(serial, serial_sz, "%s", best_serial);
            return;
        }
    }

    if (serial[0] == 0) {
        snprintf(serial, serial_sz, "Unknown");
    }
}

static void get_drive_model(const char *dev_name, char *model, size_t model_sz) {
    char path[256], vendor[64];
    model[0] = 0;
    vendor[0] = 0;

    /* 1. Try /dev/disk/by-id symlinks first: preserves full ATA/USB model string
     *    even when a USB-SATA bridge splits/truncates SCSI INQUIRY vendor+model. */
    DIR *d = opendir("/dev/disk/by-id");
    if (d) {
        struct dirent *de;
        char best_model[256] = "";
        int best_priority = 99;

        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            if (strstr(de->d_name, "-part") != NULL) continue;
            if (strncmp(de->d_name, "wwn-", 4) == 0 ||
                strncmp(de->d_name, "nvme-eui.", 9) == 0) {
                continue;
            }

            char link_path[320];
            char resolved[PATH_MAX];
            snprintf(link_path, sizeof(link_path), "/dev/disk/by-id/%s", de->d_name);
            if (realpath(link_path, resolved) != NULL) {
                const char *base = strrchr(resolved, '/');
                base = base ? base + 1 : resolved;
                if (strcmp(base, dev_name) == 0) {
                    int prio = 50;
                    const char *mstart = de->d_name;
                    if (strncmp(de->d_name, "ata-", 4) == 0) {
                        prio = 1;
                        mstart = de->d_name + 4;
                    } else if (strncmp(de->d_name, "nvme-", 5) == 0) {
                        prio = 2;
                        mstart = de->d_name + 5;
                    } else if (strncmp(de->d_name, "usb-", 4) == 0) {
                        prio = 3;
                        mstart = de->d_name + 4;
                    } else if (strncmp(de->d_name, "scsi-", 5) == 0) {
                        prio = 4;
                        mstart = de->d_name + 5;
                    }

                    if (prio < best_priority) {
                        char tmp[256];
                        snprintf(tmp, sizeof(tmp), "%s", mstart);

                        /* Strip trailing _SERIAL (and optional :0 / -0:0 USB LUN suffix) */
                        char *underscore = strrchr(tmp, '_');
                        if (underscore && underscore > tmp) {
                            *underscore = 0;
                        }

                        /* Replace udev whitespace underscores with spaces */
                        for (char *p = tmp; *p; p++) {
                            if (*p == '_') *p = ' ';
                        }

                        /* Trim trailing spaces */
                        size_t l = strlen(tmp);
                        while (l > 0 && isspace((unsigned char)tmp[l - 1])) {
                            tmp[--l] = 0;
                        }

                        if (tmp[0] != 0) {
                            snprintf(best_model, sizeof(best_model), "%s", tmp);
                            best_priority = prio;
                        }
                    }
                }
            }
        }
        closedir(d);

        if (best_model[0] != 0) {
            snprintf(model, model_sz, "%s", best_model);
            return;
        }
    }

    /* 2. Fallback to sysfs /sys/block/<dev>/device/model (prepend vendor if non-ATA) */
    snprintf(path, sizeof(path), "/sys/block/%s/device/model", dev_name);
    read_sysfs_str(path, model, model_sz);

    snprintf(path, sizeof(path), "/sys/block/%s/device/vendor", dev_name);
    read_sysfs_str(path, vendor, sizeof(vendor));

    if (model[0] != 0) {
        if (vendor[0] != 0 && strcasecmp(vendor, "ATA") != 0 &&
            strncasecmp(model, vendor, strlen(vendor)) != 0) {
            char raw_model[64];
            snprintf(raw_model, sizeof(raw_model), "%.63s", model);
            snprintf(model, model_sz, "%.31s %.95s", vendor, raw_model);
        }
        return;
    }

    snprintf(model, model_sz, "Unknown Model");
}

static void get_drive_details(const char *dev_name,
                              char *size_out, size_t size_sz,
                              char *model_out, size_t model_sz,
                              char *serial_out, size_t serial_sz,
                              char *info_out, size_t info_sz) {
    char path[256], model[128], serial[128], size_str[64], cap_col[32];
    unsigned long long sectors = 0;

    snprintf(path, sizeof(path), "/sys/block/%s/size", dev_name);
    read_sysfs_str(path, size_str, sizeof(size_str));
    sectors = strtoull(size_str, NULL, 10);

    get_drive_model(dev_name, model, sizeof(model));
    get_drive_serial(dev_name, serial, sizeof(serial), (sectors > 0));

    double gb = (double)(sectors * 512ULL) / (1000.0 * 1000.0 * 1000.0);
    if (gb >= 1000.0) {
        snprintf(cap_col, sizeof(cap_col), "%.2f TB", gb / 1000.0);
    } else {
        snprintf(cap_col, sizeof(cap_col), "%.1f GB", gb);
    }

    if (size_out && size_sz > 0) snprintf(size_out, size_sz, "%s", cap_col);
    if (model_out && model_sz > 0) snprintf(model_out, model_sz, "%s", model);
    if (serial_out && serial_sz > 0) snprintf(serial_out, serial_sz, "%s", serial);
    if (info_out && info_sz > 0) {
        /* Fixed 9-char width for capacity keeps Model aligned while saving horizontal space */
        snprintf(info_out, info_sz, "%-9s %s / %s", cap_col, model, serial);
    }
}

static void get_drive_info(const char *dev_name, char *out, size_t out_sz) {
    get_drive_details(dev_name, NULL, 0, NULL, 0, NULL, 0, out, out_sz);
}

static void get_by_path_for_dev(const char *dev_name, char *out, size_t out_sz) {
    /* Fallback to /dev/<dev_name> if topology cannot be determined */
    snprintf(out, out_sz, "/dev/%s", dev_name);

    char sys_path[64];
    char resolved[PATH_MAX];
    snprintf(sys_path, sizeof(sys_path), "/sys/block/%s", dev_name);

    ssize_t len = readlink(sys_path, resolved, sizeof(resolved) - 1);
    if (len <= 0) return;
    resolved[len] = '\0';

    const char *pci = strstr(resolved, "/pci");
    if (!pci) return;

    const char *slot_start = strchr(pci + 1, '/');
    if (!slot_start) return;
    slot_start++;
    const char *slot_end = strchr(slot_start, '/');
    if (!slot_end) return;

    char pci_slot[32];
    size_t slen = (size_t)(slot_end - slot_start);
    if (slen >= sizeof(pci_slot)) slen = sizeof(pci_slot) - 1;
    memcpy(pci_slot, slot_start, slen);
    pci_slot[slen] = '\0';

    const char *usb_if = strstr(slot_end, "/usb");
    if (usb_if) {
        const char *p = strchr(usb_if + 1, '/');
        while (p) {
            p++;
            const char *next = strchr(p, '/');
            if (!next) break;
            if (memchr(p, ':', (size_t)(next - p)) != NULL) {
                char if_name[64];
                size_t ilen = (size_t)(next - p);
                if (ilen >= sizeof(if_name)) ilen = sizeof(if_name) - 1;
                memcpy(if_name, p, ilen);
                if_name[ilen] = '\0';
                snprintf(out, out_sz, "pci-%s-usb-%s", pci_slot, if_name);
                return;
            }
            p = next;
        }
    }

    const char *ata = strstr(slot_end, "/ata");
    if (ata) {
        const char *end = strchr(ata + 1, '/');
        if (end) {
            char ata_name[32];
            size_t alen = (size_t)(end - (ata + 1));
            if (alen >= sizeof(ata_name)) alen = sizeof(ata_name) - 1;
            memcpy(ata_name, ata + 1, alen);
            ata_name[alen] = '\0';
            snprintf(out, out_sz, "pci-%s-%s", pci_slot, ata_name);
            return;
        }
    }

    snprintf(out, out_sz, "pci-%s-%s", pci_slot, dev_name);
}

/* ============================================================================
 * Process Launching & Progress Parsing
 * ============================================================================ */
static void unmount_partitions(const char *dev_name) {
    FILE *fp = setmntent("/proc/mounts", "r");
    if (!fp) return;
    char targets[32][256];
    int count = 0;

    struct mntent *ent;
    while ((ent = getmntent(fp)) != NULL && count < 32) {
        if (strncmp(ent->mnt_fsname, "/dev/", 5) == 0) {
            char base[32];
            normalize_base_disk(ent->mnt_fsname, base, sizeof(base));
            if (strcmp(base, dev_name) == 0) {
                snprintf(targets[count++], 256, "%s", ent->mnt_dir);
            }
        }
    }
    endmntent(fp);

    for (int i = 0; i < count; i++) {
        umount2(targets[i], MNT_DETACH);
    }
}

static DriveSlot *find_or_alloc_slot(const char *dev_path) {
    for (int i = 0; i < MAX_DRIVES; i++) {
        if (drives[i].state != STATE_UNUSED && strcmp(drives[i].dev_path, dev_path) == 0) {
            return &drives[i];
        }
    }
    for (int i = 0; i < MAX_DRIVES; i++) {
        if (drives[i].state == STATE_UNUSED) {
            memset(&drives[i], 0, sizeof(DriveSlot));
            return &drives[i];
        }
    }
    return NULL;
}

static void start_wipe_drive(const char *dev_name) {
    char dev_path[64];
    snprintf(dev_path, sizeof(dev_path), "/dev/%s", dev_name);

    DriveSlot *slot = find_or_alloc_slot(dev_path);
    if (!slot) return;
    if (slot->state == STATE_STARTING || slot->state == STATE_INIT_PRNG || slot->state == STATE_WIPING) {
        return;
    }

    snprintf(slot->dev_path, sizeof(slot->dev_path), "%s", dev_path);
    snprintf(slot->dev_name, sizeof(slot->dev_name), "%s", dev_name);
    get_by_path_for_dev(dev_name, slot->by_path, sizeof(slot->by_path));
    get_drive_details(dev_name,
                      slot->size, sizeof(slot->size),
                      slot->model, sizeof(slot->model),
                      slot->serial, sizeof(slot->serial),
                      slot->info, sizeof(slot->info));
    slot->info_refresh_tries = 5;
    snprintf(slot->log_path, sizeof(slot->log_path), "%s/%s.log", log_dir, dev_name);
    strcpy(slot->progress, "Starting nwipe...");

    if (opt_force) {
        unmount_partitions(dev_name);
    }

    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);

        int fd = open(slot->log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            close(fd);
        }

        char *argv[48];
        int argc = 0;
        char arg_method[96], arg_prng[96], arg_verify[96];

        argv[argc++] = "nwipe";
        argv[argc++] = "--nogui";
        argv[argc++] = "--autonuke";

        if (opt_method[0] != '\0') {
            snprintf(arg_method, sizeof(arg_method), "--method=%s", opt_method);
            argv[argc++] = arg_method;
        }
        if (opt_prng[0] != '\0') {
            snprintf(arg_prng, sizeof(arg_prng), "--prng=%s", opt_prng);
            argv[argc++] = arg_prng;
        }
        if (opt_verify[0] != '\0') {
            snprintf(arg_verify, sizeof(arg_verify), "--verify=%s", opt_verify);
            argv[argc++] = arg_verify;
        }
        if (strcmp(opt_blanking, "no") == 0) {
            argv[argc++] = "--noblank";
        }
        for (int i = 0; i < extra_arg_count && argc < 45; i++) {
            argv[argc++] = extra_args[i];
        }
        argv[argc++] = slot->dev_path;
        argv[argc] = NULL;

        execvp("nwipe", argv);
        perror("execvp nwipe");
        _exit(127);
    } else if (pid > 0) {
        slot->pid = pid;
        slot->state = STATE_STARTING;
        if (opt_notui) {
            printf("[hotplug] Started wiping %s (%s)\n", slot->dev_path, slot->info);
            fflush(stdout);
        }
    }
}

static void start_all_available_drives(void) {
    DIR *d = opendir("/sys/block");
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (strlen(de->d_name) >= 32) continue;
        if (!is_whole_disk_name(de->d_name)) continue;
        if (is_protected_disk(de->d_name)) continue;
        if (is_disk_mounted(de->d_name) && !opt_force) continue;

        start_wipe_drive(de->d_name);
    }
    closedir(d);
}

static bool log_indicates_wiping_started(const char *log_path) {
    FILE *fp = fopen(log_path, "r");
    if (!fp) return false;

    char line[512];
    bool started = false;
    while (fgets(line, sizeof(line), fp)) {
        if (strcasestr(line, "Invoking method") ||
            strcasestr(line, "Starting round") ||
            strcasestr(line, "Writing") ||
            strcasestr(line, "Blanking") ||
            strcasestr(line, "Verifying") ||
            strcasestr(line, "round 1")) {
            started = true;
            break;
        }
    }
    fclose(fp);
    return started;
}

static void update_progress_from_log(DriveSlot *slot) {
    FILE *fp = fopen(slot->log_path, "r");
    if (!fp) return;

    /* Seek near EOF so 1-second polling stays fast even on large logs */
    if (fseek(fp, 0, SEEK_END) == 0) {
        long sz = ftell(fp);
        if (sz > 4096) {
            fseek(fp, sz - 4096, SEEK_SET);
            char discard[512];
            if (!fgets(discard, sizeof(discard), fp)) {
                fclose(fp);
                return;
            }
        } else {
            fseek(fp, 0, SEEK_SET);
        }
    }

    char line[512];
    char last_pct[512] = "";
    char last_nonempty[512] = "";

    while (fgets(line, sizeof(line), fp)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) {
            line[--l] = '\0';
        }
        if (l == 0) continue;

        snprintf(last_nonempty, sizeof(last_nonempty), "%s", line);
        if (strchr(line, '%') != NULL) {
            snprintf(last_pct, sizeof(last_pct), "%s", line);
        }
    }
    fclose(fp);

    const char *chosen = (last_pct[0] != '\0') ? last_pct : last_nonempty;
    if (chosen[0] == '\0') return;

    const char *p = chosen;
    if (*p == '[') {
        const char *close_b = strchr(p, ']');
        if (close_b) {
            p = close_b + 1;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "info:", 5) == 0) p += 5;
            else if (strncmp(p, "notice:", 7) == 0) p += 7;
            while (*p == ' ' || *p == '\t') p++;
        }
    }
    snprintf(slot->progress, sizeof(slot->progress), "%s", p);
}

/* ============================================================================
 * ncurses TUI Chrome & Box Drawing (nwipe Style with "More" Indicators)
 * ============================================================================ */
static void print_centered(int y, int x_start, int width, const char *text) {
    int len = (int)strlen(text);
    int x = x_start + (width - len) / 2;
    if (x < x_start) x = x_start;
    mvprintw(y, x, "%.*s", width, text);
}

static void draw_progress_branch(int y, int x, int max_chars, const char *text) {
    if (max_chars <= 0 || !text) return;

    move(y, x);
    int used = 0;

    if (used < max_chars) {
        addch(ACS_LLCORNER);
        used++;
    }
    if (used < max_chars) {
        addch(ACS_HLINE);
        used++;
    }
    if (used < max_chars) {
        addch(ACS_HLINE);
        used++;
    }
    if (used < max_chars) {
        addch('>');
        used++;
    }
    if (used < max_chars) {
        addch(' ');
        used++;
    }

    int rem = max_chars - used;
    if (rem > 0) {
        printw("%.*s", rem, text);
    }
}

static void draw_box_panel(int top, int left, int height, int width,
                           const char *title, bool focused,
                           bool more_top, bool more_bottom) {
    if (height < 2 || width < 4) return;

    attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
    mvaddch(top, left, ACS_ULCORNER);
    mvhline(top, left + 1, ACS_HLINE, width - 2);
    mvaddch(top, left + width - 1, ACS_URCORNER);

    for (int y = top + 1; y < top + height - 1; y++) {
        mvaddch(y, left, ACS_VLINE);
        mvaddch(y, left + width - 1, ACS_VLINE);
    }

    mvaddch(top + height - 1, left, ACS_LLCORNER);
    mvhline(top + height - 1, left + 1, ACS_HLINE, width - 2);
    mvaddch(top + height - 1, left + width - 1, ACS_LRCORNER);

    int title_end = left + 2;
    if (title && title[0] != '\0') {
        char label[128];
        snprintf(label, sizeof(label), " %s ", title);
        int llen = (int)strlen(label);
        if (llen < width - 4) {
            int tx = left + (width - llen) / 2;
            mvprintw(top, tx, "%s", label);
            title_end = tx + llen;
        }
    }

    if (focused && width > 32) {
        const char *f_tag = "[SCROLL FOCUS]";
        int flen = (int)strlen(f_tag);
        if (left + 2 + flen < (left + (width / 2) - 10)) {
            attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
            mvprintw(top, left + 2, "%s", f_tag);
            attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
        }
    }

    /* nwipe-style "More" markers on top-right and bottom-right borders */
    if (more_top && width > 16) {
        int mx = left + width - 9;
        if (mx > title_end + 1) {
            attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
            mvprintw(top, mx, " More ");
            attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
        }
    }

    if (more_bottom && width > 16) {
        int mx = left + width - 9;
        attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
        mvprintw(top + height - 1, mx, " More ");
        attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
    }

    attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
}

static void draw_chrome(const char *footer_line1, const char *footer_line2) {
    static char cached_date[16] = "";
    static time_t last_date_update = 0;

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    /* Update DDMMMYYYY date every 60 seconds */
    if (cached_date[0] == '\0' || (now - last_date_update) >= 60) {
        strftime(cached_date, sizeof(cached_date), "%d%b%Y", &tm_now);
        last_date_update = now;
    }

    /* Format 24-hour hh:mm:ss time every redraw (1-second cadence) */
    char time_str[16];
    strftime(time_str, sizeof(time_str), "%H:%M:%S", &tm_now);

    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    bkgd(COLOR_PAIR(CP_DEFAULT));
    erase();

    /* Top bar: left-justified date, centered title, right-justified 24h time */
    attron(COLOR_PAIR(CP_HEADER) | A_BOLD);
    mvhline(0, 0, ' ', cols);
    print_centered(0, 0, cols, APP_TITLE);

    int title_len = (int)strlen(APP_TITLE);
    int date_len = (int)strlen(cached_date);
    int time_len = (int)strlen(time_str);
    if (cols >= date_len + title_len + time_len + 4) {
        mvprintw(0, 1, "%s", cached_date);
        mvprintw(0, cols - time_len - 1, "%s", time_str);
    }

    /* Two-line hotkey help bar at bottom */
    mvhline(rows - 2, 0, ' ', cols);
    if (footer_line1 && footer_line1[0] != '\0') {
        print_centered(rows - 2, 0, cols, footer_line1);
    }

    mvhline(rows - 1, 0, ' ', cols);
    if (footer_line2 && footer_line2[0] != '\0') {
        print_centered(rows - 1, 0, cols, footer_line2);
    }
    attroff(COLOR_PAIR(CP_HEADER) | A_BOLD);
}

static void draw_options_box(int top, int left, int width, bool include_logs) {
    int height = include_logs ? 5 : 4;
    draw_box_panel(top, left, height, width, "Options", false, false, false);

    int inner_w = width - 4;
    int col2_x = left + 2 + (inner_w / 2);

    attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
    mvprintw(top + 1, left + 2, "Method:   ");
    attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
    printw("%-20s", opt_method[0] ? opt_method : "default");
    attroff(COLOR_PAIR(CP_ACTIVE));

    mvprintw(top + 1, col2_x, "PRNG:     ");
    attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
    printw("%-24s", opt_prng[0] ? opt_prng : "default");
    attroff(COLOR_PAIR(CP_ACTIVE));

    mvprintw(top + 2, left + 2, "Verify:   ");
    attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
    printw("%-20s", opt_verify[0] ? opt_verify : "default");
    attroff(COLOR_PAIR(CP_ACTIVE));

    mvprintw(top + 2, col2_x, "Blanking: ");
    attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
    printw("%-12s  Force: %s",
           opt_blanking[0] ? opt_blanking : "default",
           opt_force ? "YES" : "NO");
    attroff(COLOR_PAIR(CP_ACTIVE));

    if (include_logs) {
        mvprintw(top + 3, left + 2, "Logs:     ");
        attroff(A_BOLD);
        attron(COLOR_PAIR(CP_DEFAULT));
        mvprintw(top + 3, left + 12, "%.*s", inner_w - 10, log_dir);
    }
    attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
}

static void run_option_menu(const char *title, char *target_buf, size_t buf_sz,
                            const MenuOption *opts, int opt_count) {
    int cursor = 0;
    for (int i = 0; i < opt_count; i++) {
        if (strcmp(target_buf, opts[i].value) == 0) {
            cursor = i + 1;
            break;
        }
    }

    timeout(1000);
    while (keep_running) {
        int rows, cols;
        getmaxyx(stdscr, rows, cols);
        (void)rows;

        draw_chrome("Up/Down or 0-9=Select   Enter=Confirm",
                    "Ctrl+C=Quit");

        int total_items = opt_count + 1;
        int box_w = (cols > 78) ? 76 : cols - 4;
        int box_l = (cols - box_w) / 2;
        int box_t = 2;
        int box_h = total_items + 2;

        draw_box_panel(box_t, box_l, box_h, box_w, title, false, false, false);

        for (int idx = 0; idx < total_items; idx++) {
            int y = box_t + 1 + idx;
            const char *val = (idx == 0) ? "default" : opts[idx - 1].value;
            const char *desc = (idx == 0) ? "Let nwipe choose default" : opts[idx - 1].desc;

            if (idx == cursor) {
                attron(COLOR_PAIR(CP_HIGHLIGHT) | A_BOLD);
                mvhline(y, box_l + 2, ' ', box_w - 4);
                mvprintw(y, box_l + 3, "[%d] %-24s  %s", idx, val, desc);
                attroff(COLOR_PAIR(CP_HIGHLIGHT) | A_BOLD);
            } else {
                attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                mvprintw(y, box_l + 3, "[%d] %-24s  %s", idx, val, desc);
                attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
            }
        }
        refresh();

        int ch = getch();
        if (ch == ERR || ch == KEY_RESIZE) continue;
        if (is_exit_key(ch)) break;

        if (ch == KEY_UP || ch == 'k') {
            cursor = (cursor - 1 + total_items) % total_items;
        } else if (ch == KEY_DOWN || ch == 'j') {
            cursor = (cursor + 1) % total_items;
        } else if (ch >= '0' && ch <= '9') {
            int num = ch - '0';
            if (num < total_items) {
                cursor = num;
                snprintf(target_buf, buf_sz, "%s", (cursor == 0) ? "" : opts[cursor - 1].value);
                break;
            }
        } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            snprintf(target_buf, buf_sz, "%s", (cursor == 0) ? "" : opts[cursor - 1].value);
            break;
        }
    }
    timeout(-1);
}

static void step0_startup_countdown(void) {
    static const MenuOption methods[] = {
        {"zero",       "Quick zero fill (1 pass)"},
        {"dodshort",   "DoD 5220.22-M short (3 passes)"},
        {"dod522022m", "DoD 5220.22-M full (7 passes)"},
        {"gutmann",    "Gutmann method (35 passes)"},
        {"ops2",       "RCMP TSSIT OPS-II (8 passes)"},
        {"random",     "PRNG stream (1 pass)"},
        {"is5",        "HMG IS5 enhanced (3 passes)"},
        {"bruce7",     "Schneier Bruce7 (7 passes)"}
    };
    static const MenuOption prngs[] = {
        {"mersenne",                "Mersenne Twister"},
        {"twister",                 "Mersenne Twister alias"},
        {"isaac",                   "ISAAC CSPRNG (32-bit)"},
        {"isaac64",                 "ISAAC-64 CSPRNG (64-bit)"},
        {"add_lagg_fibonacci_prng", "Additive Lagged Fibonacci"},
        {"xoroshiro256_prng",       "Xoroshiro-256"},
        {"splitmix64",              "SplitMix64 (64-bit)"},
        {"aes_ctr_prng",            "AES-256-CTR (CSPRNG)"},
        {"chacha20",                "ChaCha20 (CSPRNG)"}
    };
    static const MenuOption verifies[] = {
        {"off",  "No verification"},
        {"last", "Verify final pass only"},
        {"all",  "Verify every pass"}
    };
    static const MenuOption blankings[] = {
        {"yes", "Perform final zero blanking pass"},
        {"no",  "Disable final blanking (--noblank)"}
    };

    bool customize = false;
    timeout(1000);

    for (int sec = 5; sec > 0 && keep_running; sec--) {
        int rows, cols;
        getmaxyx(stdscr, rows, cols);

        draw_chrome("c=Configure Wipe Options   Enter=Continue Now",
                    "Ctrl+C=Quit");

        int box_w = cols - 2;
        draw_options_box(1, 1, box_w, true);

        int info_h = rows - 8;
        if (info_h < 5) info_h = 5;
        draw_box_panel(6, 1, info_h, box_w, "Startup", false, false, false);

        attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
        mvprintw(8, 4, "Review active wipe settings above.");
        mvprintw(9, 4, "Mounted drives are %s.",
                 opt_force ? "UNLOCKED (--force enabled)" : "LOCKED (pass --force to unlock)");
        attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);

        attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
        mvprintw(11, 4, "Press 'c' to customize options, or Enter to continue (auto-continuing in %ds)...", sec);
        attroff(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
        refresh();

        int ch = getch();
        if (ch != ERR) {
            if (is_exit_key(ch)) break;
            if (ch == 'c' || ch == 'C') {
                customize = true;
            }
            break;
        }
    }

    timeout(-1);

    if (customize && keep_running) {
        run_option_menu("Select Wipe Method", opt_method, sizeof(opt_method), methods, 8);
        if (!keep_running) return;
        run_option_menu("Select PRNG Type", opt_prng, sizeof(opt_prng), prngs, 9);
        if (!keep_running) return;
        run_option_menu("Select Verification Mode", opt_verify, sizeof(opt_verify), verifies, 3);
        if (!keep_running) return;
        run_option_menu("Select Final Blanking Pass", opt_blanking, sizeof(opt_blanking), blankings, 2);
    }
}

static void scan_available_disks(char avail_names[][32],
                                 char avail_by_path[][256],
                                 char avail_info[][256],
                                 bool is_mounted[],
                                 bool selected[],
                                 int *count,
                                 bool force_refresh) {
    char prev_names[MAX_DRIVES][32];
    char prev_by_path[MAX_DRIVES][256];
    char prev_info[MAX_DRIVES][256];
    bool prev_selected[MAX_DRIVES];
    int prev_count = *count;
    if (prev_count > MAX_DRIVES) prev_count = MAX_DRIVES;

    for (int i = 0; i < prev_count; i++) {
        snprintf(prev_names[i], 32, "%s", avail_names[i]);
        snprintf(prev_by_path[i], 256, "%s", avail_by_path[i]);
        snprintf(prev_info[i], 256, "%s", avail_info[i]);
        prev_selected[i] = selected[i];
    }

    int new_count = 0;
    DIR *d = opendir("/sys/block");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && new_count < MAX_DRIVES) {
            if (de->d_name[0] == '.') continue;
            if (strlen(de->d_name) >= 32) continue;
            if (!is_whole_disk_name(de->d_name)) continue;
            if (is_protected_disk(de->d_name)) continue;

            snprintf(avail_names[new_count], 32, "%s", de->d_name);
            is_mounted[new_count] = is_disk_mounted(de->d_name);
            selected[new_count] = false;

            int cached_idx = -1;
            for (int k = 0; k < prev_count; k++) {
                if (strcmp(prev_names[k], de->d_name) == 0) {
                    selected[new_count] = prev_selected[k];
                    cached_idx = k;
                    break;
                }
            }

            if (!force_refresh && cached_idx >= 0 &&
                strstr(prev_info[cached_idx], "Unknown") == NULL) {
                snprintf(avail_by_path[new_count], 256, "%s", prev_by_path[cached_idx]);
                snprintf(avail_info[new_count], 256, "%s", prev_info[cached_idx]);
                if (strncmp(avail_by_path[new_count], "/dev/", 5) == 0) {
                    get_by_path_for_dev(de->d_name, avail_by_path[new_count], 256);
                }
            } else {
                get_by_path_for_dev(de->d_name, avail_by_path[new_count], 256);
                get_drive_info(de->d_name, avail_info[new_count], 256);
            }
            new_count++;
        }
        closedir(d);
    }

    for (int i = 0; i < new_count - 1; i++) {
        for (int j = i + 1; j < new_count; j++) {
            if (strcmp(avail_names[i], avail_names[j]) > 0) {
                char tmp_n[32], tmp_bp[256], tmp_i[256];
                bool tmp_m, tmp_s;
                strcpy(tmp_n, avail_names[i]);
                strcpy(avail_names[i], avail_names[j]);
                strcpy(avail_names[j], tmp_n);
                strcpy(tmp_bp, avail_by_path[i]);
                strcpy(avail_by_path[i], avail_by_path[j]);
                strcpy(avail_by_path[j], tmp_bp);
                strcpy(tmp_i, avail_info[i]);
                strcpy(avail_info[i], avail_info[j]);
                strcpy(avail_info[j], tmp_i);
                tmp_m = is_mounted[i];
                is_mounted[i] = is_mounted[j];
                is_mounted[j] = tmp_m;
                tmp_s = selected[i];
                selected[i] = selected[j];
                selected[j] = tmp_s;
            }
        }
    }

    *count = new_count;
}

static void step1_drive_selection(int nl_sock) {
    char avail_names[MAX_DRIVES][32];
    char avail_by_path[MAX_DRIVES][256];
    char avail_info[MAX_DRIVES][256];
    bool is_mounted[MAX_DRIVES] = {false};
    bool selected[MAX_DRIVES] = {false};
    int count = 0;

    draw_chrome("Scanning drives...", "Please wait...");
    draw_box_panel(2, 1, 5, COLS - 2, "Initializing", false, false, false);
    mvprintw(4, 4, "Scanning block devices and querying drive info...");
    refresh();

    scan_available_disks(avail_names, avail_by_path, avail_info, is_mounted, selected, &count, true);

    int cursor = 0;
    int scroll_offset = 0;
    char status_msg[128] = "";

    timeout(1000);
    while (keep_running) {
        bool uevent_seen = false;
        if (nl_sock >= 0) {
            char nl_buf[4096];
            while (recv(nl_sock, nl_buf, sizeof(nl_buf), 0) > 0) {
                uevent_seen = true;
            }
        }
        scan_available_disks(avail_names, avail_by_path, avail_info, is_mounted, selected, &count, uevent_seen);
        if (cursor >= count) {
            cursor = (count > 0) ? (count - 1) : 0;
        }
        if (scroll_offset >= count) {
            scroll_offset = 0;
        }

        int rows, cols;
        getmaxyx(stdscr, rows, cols);

        if (has_font_script) {
            draw_chrome("S=Start   Space=Select   a=All   n=None   p=Toggle Path   F=Font Size",
                        "Up/Down/PgUp/PgDn=Scroll   Ctrl+C=Quit");
        } else {
            draw_chrome("S=Start   Space=Select   a=All   n=None   p=Toggle Path",
                        "Up/Down/PgUp/PgDn=Scroll   Ctrl+C=Quit");
        }

        int box_w = cols - 2;
        draw_options_box(1, 1, box_w, false);

        int list_top = 5;
        int list_h = rows - list_top - 2;
        if (list_h < 6) list_h = 6;

        int lines_per_item = show_by_path ? 2 : 1;
        int inner_rows = list_h - 5;
        if (inner_rows < lines_per_item) inner_rows = lines_per_item;
        int visible_items = inner_rows / lines_per_item;
        if (visible_items < 1) visible_items = 1;

        if (cursor < scroll_offset) {
            scroll_offset = cursor;
        } else if (cursor >= scroll_offset + visible_items) {
            scroll_offset = cursor - visible_items + 1;
        }
        if (scroll_offset < 0) scroll_offset = 0;

        bool more_top = (scroll_offset > 0);
        bool more_bottom = (scroll_offset + visible_items < count);

        char box_title[80];
        snprintf(box_title, sizeof(box_title), "Disks Available for Wiping (%d) [%s]",
                 count, show_by_path ? "by-path" : "dev");
        draw_box_panel(list_top, 1, list_h, box_w, box_title, false, more_top, more_bottom);

        attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
        if (opt_force) {
            mvprintw(list_top + 1, 3, "Select drives to wipe (--force active: mounted drives are unlocked):");
        } else {
            mvprintw(list_top + 1, 3, "Select drives to wipe (mounted drives are locked; use --force to unlock):");
        }
        attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);

        int path_col_w = 13;
        int info_col_w = box_w - (path_col_w + 14);
        if (info_col_w < 8) info_col_w = 8;

        for (int r = 0; r < visible_items && (scroll_offset + r) < count; r++) {
            int i = scroll_offset + r;
            int y = list_top + 3 + (r * lines_per_item);
            bool locked = (is_mounted[i] && !opt_force);
            const char *mount_tag = is_mounted[i] ? " [MOUNTED]" : "";
            const char *badge = locked ? "[  -  ]" : (selected[i] ? "[clear]" : "[     ]");

            if (show_by_path) {
                int full_line_w = box_w - 14;
                if (full_line_w < 8) full_line_w = 8;
                int indent_info_w = box_w - 17;
                if (indent_info_w < 8) indent_info_w = 8;

                if (i == cursor) {
                    attron(COLOR_PAIR(CP_HIGHLIGHT) | A_BOLD);
                    mvhline(y, 3, ' ', box_w - 6);
                    mvprintw(y, 4, ">%s %.*s%s",
                             badge,
                             full_line_w, avail_by_path[i], mount_tag);
                    mvhline(y + 1, 3, ' ', box_w - 6);
                    mvprintw(y + 1, 13, "%.*s", indent_info_w, avail_info[i]);
                    attroff(COLOR_PAIR(CP_HIGHLIGHT) | A_BOLD);
                } else if (locked) {
                    attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
                    mvprintw(y, 4, " %s %.*s%s", badge, full_line_w, avail_by_path[i], mount_tag);
                    mvprintw(y + 1, 13, "%.*s", indent_info_w, avail_info[i]);
                    attroff(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
                } else {
                    attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                    mvprintw(y, 4, " %s %.*s%s",
                             badge,
                             full_line_w, avail_by_path[i], mount_tag);
                    mvprintw(y + 1, 13, "%.*s", indent_info_w, avail_info[i]);
                    attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                }
            } else {
                char disp_dev[64];
                snprintf(disp_dev, sizeof(disp_dev), "/dev/%s", avail_names[i]);

                if (i == cursor) {
                    attron(COLOR_PAIR(CP_HIGHLIGHT) | A_BOLD);
                    mvhline(y, 3, ' ', box_w - 6);
                    mvprintw(y, 4, ">%s %-*.*s %.*s%s",
                             badge,
                             path_col_w, path_col_w, disp_dev,
                             info_col_w, avail_info[i], mount_tag);
                    attroff(COLOR_PAIR(CP_HIGHLIGHT) | A_BOLD);
                } else if (locked) {
                    attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
                    mvprintw(y, 4, " %s %-*.*s %.*s%s",
                             badge,
                             path_col_w, path_col_w, disp_dev,
                             info_col_w, avail_info[i], mount_tag);
                    attroff(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
                } else {
                    attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                    mvprintw(y, 4, " %s %-*.*s %.*s%s",
                             badge,
                             path_col_w, path_col_w, disp_dev,
                             info_col_w, avail_info[i], mount_tag);
                    attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                }
            }
        }

        int warn_avail = box_w - 8;
        if (warn_avail < 1) warn_avail = 1;

        const char *banner_text;
        if (status_msg[0] != '\0') {
            banner_text = status_msg;
        } else if (warn_avail >= 84) {
            banner_text = "WARNING: Pressing S enables hot-plug auto-wipe (inserted drives wipe immediately).";
        } else if (warn_avail >= 70) {
            banner_text = "WARNING: 'S' arms hot-plug auto-wipe (inserted drives wipe immediately).";
        } else {
            banner_text = "WARNING: 'S' arms hot-plug auto-wipe for newly inserted drives!";
        }

        attron(COLOR_PAIR(CP_ERROR) | A_BOLD);
        mvprintw(list_top + list_h - 2, 3, " %.*s ", warn_avail, banner_text);
        attroff(COLOR_PAIR(CP_ERROR) | A_BOLD);

        refresh();

        int ch = getch();
        if (ch == ERR || ch == KEY_RESIZE) {
            continue;
        }
        if (is_exit_key(ch)) break;

        status_msg[0] = '\0';
        if (ch == KEY_UP || ch == 'k') {
            if (count > 0) cursor = (cursor - 1 + count) % count;
        } else if (ch == KEY_DOWN || ch == 'j') {
            if (count > 0) cursor = (cursor + 1) % count;
        } else if (ch == KEY_PPAGE) {
            if (count > 0) {
                cursor -= visible_items;
                if (cursor < 0) cursor = 0;
            }
        } else if (ch == KEY_NPAGE) {
            if (count > 0) {
                cursor += visible_items;
                if (cursor >= count) cursor = count - 1;
            }
        } else if (ch == 'p' || ch == 'P') {
            show_by_path = !show_by_path;
        } else if (ch == ' ') {
            if (count > 0) {
                if (is_mounted[cursor] && !opt_force) {
                    snprintf(status_msg, sizeof(status_msg),
                             "/dev/%s is mounted and cannot be selected without --force.", avail_names[cursor]);
                } else {
                    selected[cursor] = !selected[cursor];
                }
            }
        } else if (ch == 'a' || ch == 'A') {
            int skipped = 0;
            for (int i = 0; i < count; i++) {
                if (is_mounted[i] && !opt_force) {
                    skipped++;
                } else {
                    selected[i] = true;
                }
            }
            if (skipped > 0) {
                snprintf(status_msg, sizeof(status_msg),
                         "Selected unmounted drives (%d mounted drive(s) skipped; use --force).", skipped);
            }
        } else if (ch == 'n' || ch == 'N') {
            for (int i = 0; i < count; i++) selected[i] = false;
        } else if (ch == 's') {
            snprintf(status_msg, sizeof(status_msg),
                     "Press Shift+S (capital S) to start wiping.");
        } else if (ch == 'S') {
            for (int i = 0; i < count; i++) {
                if (selected[i] && (!is_mounted[i] || opt_force)) {
                    start_wipe_drive(avail_names[i]);
                }
            }
            break;
        } else if (has_font_script && (ch == 'f' || ch == 'F')) {
            toggle_font_size();
        }
    }
    timeout(-1);
}

/* ============================================================================
 * Netlink Uevent Hot-Plug Handling
 * ============================================================================ */
static int open_udev_netlink(void) {
    int sock = socket(PF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (sock < 0) return -1;

    struct sockaddr_nl addr;
    memset(&addr, 0, sizeof(addr));
    addr.nl_family = AF_NETLINK;
    addr.nl_pid = getpid();
    addr.nl_groups = 1;

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        return -1;
    }
    return sock;
}

static void process_netlink_events(int nl_sock) {
    if (nl_sock < 0) return;

    char buf[4096];
    ssize_t len;
    while ((len = recv(nl_sock, buf, sizeof(buf) - 1, 0)) > 0) {
        buf[len] = '\0';
        const char *action = NULL;
        const char *subsys = NULL;
        const char *devname = NULL;
        const char *devtype = NULL;

        ssize_t pos = 0;
        while (pos < len) {
            const char *kv = buf + pos;
            if (strncmp(kv, "ACTION=", 7) == 0) action = kv + 7;
            else if (strncmp(kv, "SUBSYSTEM=", 10) == 0) subsys = kv + 10;
            else if (strncmp(kv, "DEVNAME=", 8) == 0) devname = kv + 8;
            else if (strncmp(kv, "DEVTYPE=", 8) == 0) devtype = kv + 8;
            pos += (ssize_t)strlen(kv) + 1;
        }

        if (action && subsys && devname && strcmp(subsys, "block") == 0) {
            if (devtype && strcmp(devtype, "disk") != 0) continue;

            if (strcmp(action, "add") == 0) {
                usleep(500000);
                if (is_whole_disk_name(devname) && !is_protected_disk(devname)) {
                    if (!is_disk_mounted(devname) || opt_force) {
                        start_wipe_drive(devname);
                    }
                }
            } else if (strcmp(action, "remove") == 0) {
                char dev_path[64];
                snprintf(dev_path, sizeof(dev_path), "/dev/%s", devname);
                for (int i = 0; i < MAX_DRIVES; i++) {
                    if ((drives[i].state == STATE_COMPLETED || drives[i].state == STATE_FAILED) &&
                        strcmp(drives[i].dev_path, dev_path) == 0) {
                        drives[i].state = STATE_UNUSED;
                    }
                }
            }
        }
    }
}

/* ============================================================================
 * Step 2: Live Monitoring & Hot-Plug Dashboard Loop (Scrollable Panes / Headless)
 * ============================================================================ */
static void step2_monitor_dashboard(int nl_sock) {
    time_t last_poll = 0;
    int active_offset = 0;
    int ready_offset = 0;
    int focused_pane = 0; /* 0 = Active Wipes, 1 = Ready for Removal */

    while (keep_running) {
        process_netlink_events(nl_sock);

        time_t now = time(NULL);
        if (now - last_poll >= POLL_INTERVAL_SEC) {
            last_poll = now;

            for (int i = 0; i < MAX_DRIVES; i++) {
                if (drives[i].state == STATE_UNUSED) continue;

                if (drives[i].state == STATE_COMPLETED || drives[i].state == STATE_FAILED) {
                    char sys_path[128];
                    snprintf(sys_path, sizeof(sys_path), "/sys/block/%s", drives[i].dev_name);
                    if (access(sys_path, F_OK) != 0) {
                        drives[i].state = STATE_UNUSED;
                        continue;
                    }
                }

                if (strncmp(drives[i].by_path, "/dev/", 5) == 0) {
                    get_by_path_for_dev(drives[i].dev_name, drives[i].by_path, sizeof(drives[i].by_path));
                }
                if (strstr(drives[i].info, "Unknown") != NULL || drives[i].info_refresh_tries > 0) {
                    if (drives[i].info_refresh_tries > 0) {
                        drives[i].info_refresh_tries--;
                    }
                    get_drive_details(drives[i].dev_name,
                                      drives[i].size, sizeof(drives[i].size),
                                      drives[i].model, sizeof(drives[i].model),
                                      drives[i].serial, sizeof(drives[i].serial),
                                      drives[i].info, sizeof(drives[i].info));
                }
            }

            for (int i = 0; i < MAX_DRIVES; i++) {
                if (drives[i].state != STATE_STARTING &&
                    drives[i].state != STATE_INIT_PRNG &&
                    drives[i].state != STATE_WIPING) {
                    continue;
                }

                int status = 0;
                pid_t r = waitpid(drives[i].pid, &status, WNOHANG);
                if (r == 0) {
                    if (log_indicates_wiping_started(drives[i].log_path)) {
                        drives[i].state = STATE_WIPING;
                        kill(drives[i].pid, SIGUSR1);
                    } else {
                        drives[i].state = STATE_INIT_PRNG;
                    }
                } else if (r == drives[i].pid) {
                    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                        drives[i].state = STATE_COMPLETED;
                        drives[i].exit_code = 0;
                        if (opt_notui) {
                            printf("[hotplug] Completed %s (%s)\n", drives[i].dev_path, drives[i].info);
                            fflush(stdout);
                        }
                    } else {
                        drives[i].state = STATE_FAILED;
                        drives[i].exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                        if (opt_notui) {
                            printf("[hotplug] Failed %s (%s) exit=%d\n",
                                   drives[i].dev_path, drives[i].info, drives[i].exit_code);
                            fflush(stdout);
                        }
                    }
                }
            }

            usleep(50000);

            for (int i = 0; i < MAX_DRIVES; i++) {
                if (drives[i].state == STATE_STARTING ||
                    drives[i].state == STATE_INIT_PRNG ||
                    drives[i].state == STATE_WIPING) {
                    update_progress_from_log(&drives[i]);
                }
            }
        }

        if (opt_notui) {
            usleep(250000);
            continue;
        }

        /* Build index lists for Active and Ready drives */
        int active_idx[MAX_DRIVES];
        int active_count = 0;
        int ready_idx[MAX_DRIVES];
        int ready_count = 0;

        for (int i = 0; i < MAX_DRIVES; i++) {
            if (drives[i].state == STATE_STARTING ||
                drives[i].state == STATE_INIT_PRNG ||
                drives[i].state == STATE_WIPING) {
                active_idx[active_count++] = i;
            } else if (drives[i].state == STATE_COMPLETED ||
                       drives[i].state == STATE_FAILED) {
                ready_idx[ready_count++] = i;
            }
        }

        int rows, cols;
        getmaxyx(stdscr, rows, cols);

        if (has_font_script) {
            draw_chrome("Up/Down/PgUp/PgDn=Scroll   Tab=Switch Box   p=Toggle Path   F=Font Size   Hot-Plug: ACTIVE",
                        "WARNING: Inserting a drive into a bay IMMEDIATELY wipes it!   Ctrl+C=Quit");
        } else {
            draw_chrome("Up/Down/PgUp/PgDn=Scroll   Tab=Switch Box   p=Toggle Path   Hot-Plug: ACTIVE",
                        "WARNING: Inserting a drive into a bay IMMEDIATELY wipes it!   Ctrl+C=Quit");
        }

        int box_w = cols - 2;
        draw_options_box(1, 1, box_w, true);

        int rem_rows = rows - 8;
        int ready_h = 0;
        int active_h = 0;

        if (rem_rows >= 7) {
            ready_h = rem_rows / 3;
            if (ready_h < 3) ready_h = 3;
            active_h = rem_rows - ready_h;
            if (active_h < 4) {
                active_h = 4;
                ready_h = rem_rows - active_h;
            }
        } else if (rem_rows >= 3) {
            ready_h = 3;
            active_h = rem_rows - ready_h;
        } else {
            active_h = rem_rows;
            ready_h = 0;
        }

        int active_cap = 1;
        if (active_h >= 3) {
            int active_inner_rows = active_h - 2;
            active_cap = active_inner_rows / 2;
            if (active_cap < 1) active_cap = 1;

            if (active_offset > active_count - active_cap) {
                active_offset = active_count - active_cap;
            }
            if (active_offset < 0) active_offset = 0;

            bool active_more_top = (active_offset > 0);
            bool active_more_bot = (active_offset + active_cap < active_count);

            char active_title[64];
            snprintf(active_title, sizeof(active_title), "Active Wipes (%d)", active_count);
            draw_box_panel(6, 1, active_h, box_w, active_title,
                           (focused_pane == 0), active_more_top, active_more_bot);

            if (active_count == 0) {
                int banner_w = box_w - 6;
                if (banner_w > 4) {
                    const char *warn1 = "WARNING: HOT-PLUG AUTO-WIPE IS ARMED!";
                    const char *warn2 = "Any drive inserted into a hot-plug bay will IMMEDIATELY begin wiping!";
                    int start_y = (active_h >= 5) ? 8 : 7;

                    attron(COLOR_PAIR(CP_ERROR) | A_BOLD);
                    mvhline(start_y, 3, ' ', banner_w);
                    print_centered(start_y, 3, banner_w, warn1);

                    if (start_y + 1 < 6 + active_h - 1) {
                        mvhline(start_y + 1, 3, ' ', banner_w);
                        print_centered(start_y + 1, 3, banner_w, warn2);
                    }
                    attroff(COLOR_PAIR(CP_ERROR) | A_BOLD);
                }
            } else {
                int path_w = 13;
                if (show_by_path) {
                    for (int k = 0; k < active_count; k++) {
                        int len = (int)strlen(drives[active_idx[k]].by_path);
                        if (len > path_w) path_w = len;
                    }
                    int max_path_w = box_w - 48;
                    if (max_path_w < 16) max_path_w = 16;
                    if (path_w > max_path_w) path_w = max_path_w;
                }
                int rem_info = box_w - (6 + path_w);
                if (rem_info < 6) rem_info = 6;

                int y = 7;
                for (int k = 0; k < active_cap && (active_offset + k) < active_count; k++) {
                    int idx = active_idx[active_offset + k];
                    const char *disp_path = show_by_path ? drives[idx].by_path : drives[idx].dev_path;

                    attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                    mvprintw(y, 3, "%-*.*s %.*s", path_w, path_w, disp_path, rem_info, drives[idx].info);
                    attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                    y++;

                    if (y < 6 + active_h - 1) {
                        attron(COLOR_PAIR(CP_DEFAULT));
                        draw_progress_branch(y, 5, box_w - 8, drives[idx].progress);
                        attroff(COLOR_PAIR(CP_DEFAULT));
                        y++;
                    }
                }
            }
        }

        int ready_top = 6 + active_h;
        int ready_lines_per_item = show_by_path ? 2 : 1;
        int ready_cap = 1;
        if (ready_h >= 3) {
            ready_cap = (ready_h - 2) / ready_lines_per_item;
            if (ready_cap < 1) ready_cap = 1;

            if (ready_offset > ready_count - ready_cap) {
                ready_offset = ready_count - ready_cap;
            }
            if (ready_offset < 0) ready_offset = 0;

            bool ready_more_top = (ready_offset > 0);
            bool ready_more_bot = (ready_offset + ready_cap < ready_count);

            char ready_title[80];
            snprintf(ready_title, sizeof(ready_title),
                     "Ready for Removal - Swap Drives Now (%d)", ready_count);
            draw_box_panel(ready_top, 1, ready_h, box_w, ready_title,
                           (focused_pane == 1), ready_more_top, ready_more_bot);

            if (ready_count == 0) {
                attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                mvprintw(ready_top + 1, 3, "No finished drives awaiting removal.");
                attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
            } else {
                int ry = ready_top + 1;
                for (int k = 0; k < ready_cap && (ready_offset + k) < ready_count; k++) {
                    int idx = ready_idx[ready_offset + k];

                    if (drives[idx].state == STATE_COMPLETED) {
                        attron(COLOR_PAIR(CP_DONE) | A_BOLD);
                        mvprintw(ry, 3, " DONE ");
                        attroff(COLOR_PAIR(CP_DONE) | A_BOLD);

                        attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                        if (show_by_path) {
                            mvprintw(ry, 11, "%.*s - COMPLETED", box_w - 26, drives[idx].by_path);
                            ry++;
                            if (ry < ready_top + ready_h - 1) {
                                mvprintw(ry, 11, "%.*s", box_w - 14, drives[idx].info);
                                ry++;
                            }
                        } else {
                            int path_w = 12;
                            int rem_info = box_w - (25 + path_w);
                            if (rem_info < 6) rem_info = 6;
                            mvprintw(ry, 11, "%-*.*s %.*s - COMPLETED",
                                     path_w, path_w, drives[idx].dev_path, rem_info, drives[idx].info);
                            ry++;
                        }
                        attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                    } else {
                        attron(COLOR_PAIR(CP_ERROR) | A_BOLD);
                        mvprintw(ry, 3, " ERROR ");
                        attroff(COLOR_PAIR(CP_ERROR) | A_BOLD);

                        attron(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                        if (show_by_path) {
                            mvprintw(ry, 11, "%.*s - FAILED (Exit: %d)",
                                     box_w - 34, drives[idx].by_path, drives[idx].exit_code);
                            ry++;
                            if (ry < ready_top + ready_h - 1) {
                                mvprintw(ry, 11, "%.*s", box_w - 14, drives[idx].info);
                                ry++;
                            }
                        } else {
                            int path_w = 12;
                            int rem_info = box_w - (33 + path_w);
                            if (rem_info < 6) rem_info = 6;
                            mvprintw(ry, 11, "%-*.*s %.*s - FAILED (Exit: %d)",
                                     path_w, path_w, drives[idx].dev_path, rem_info, drives[idx].info,
                                     drives[idx].exit_code);
                            ry++;
                        }
                        attroff(COLOR_PAIR(CP_DEFAULT) | A_BOLD);
                    }
                }
            }
        }

        refresh();
        timeout(250);
        int ch = getch();
        if (ch == KEY_RESIZE) {
            continue;
        }
        if (is_exit_key(ch)) {
            break;
        }

        if (ch == 'p' || ch == 'P') {
            show_by_path = !show_by_path;
        } else if (ch == '\t' || ch == KEY_BTAB) {
            focused_pane = 1 - focused_pane;
        } else if (ch == '1') {
            focused_pane = 0;
        } else if (ch == '2') {
            focused_pane = 1;
        } else if (ch == KEY_UP || ch == 'k') {
            if (focused_pane == 0 && active_offset > 0) active_offset--;
            else if (focused_pane == 1 && ready_offset > 0) ready_offset--;
        } else if (ch == KEY_DOWN || ch == 'j') {
            if (focused_pane == 0 && active_offset + active_cap < active_count) active_offset++;
            else if (focused_pane == 1 && ready_offset + ready_cap < ready_count) ready_offset++;
        } else if (ch == KEY_PPAGE) {
            if (focused_pane == 0) {
                active_offset -= active_cap;
                if (active_offset < 0) active_offset = 0;
            } else {
                ready_offset -= ready_cap;
                if (ready_offset < 0) ready_offset = 0;
            }
        } else if (ch == KEY_NPAGE) {
            if (focused_pane == 0) {
                active_offset += active_cap;
                if (active_offset > active_count - active_cap) {
                    active_offset = (active_count > active_cap) ? (active_count - active_cap) : 0;
                }
            } else {
                ready_offset += ready_cap;
                if (ready_offset > ready_count - ready_cap) {
                    ready_offset = (ready_count > ready_cap) ? (ready_count - ready_cap) : 0;
                }
            }
        } else if (has_font_script && (ch == 'f' || ch == 'F')) {
            toggle_font_size();
        }
    }
}

/* ============================================================================
 * http/json request handling
 * ============================================================================ */

#define HTTP_STATUS_PORT 8080

static void read_sysfs_trimmed(const char *path, char *out, size_t out_sz) {
    out[0] = '\0';
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    if (fgets(out, (int)out_sz, fp)) {
        size_t len = strlen(out);
        while (len > 0 && isspace((unsigned char)out[len - 1])) {
            out[--len] = '\0';
        }
        char *p = out;
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (p != out) {
            memmove(out, p, strlen(p) + 1);
        }
    }
    fclose(fp);
}

static void get_host_identity(char *host_buf, size_t host_sz,
                              char *uuid_buf, size_t uuid_sz,
                              char *serial_buf, size_t serial_sz) {
    if (gethostname(host_buf, host_sz) != 0 || host_buf[0] == '\0') {
        snprintf(host_buf, host_sz, "shredos-node");
    }
    host_buf[host_sz - 1] = '\0';

    read_sysfs_trimmed("/sys/class/dmi/id/product_uuid", uuid_buf, uuid_sz);
    if (uuid_buf[0] == '\0') {
        read_sysfs_trimmed("/etc/machine-id", uuid_buf, uuid_sz);
    }
    if (uuid_buf[0] == '\0') {
        snprintf(uuid_buf, uuid_sz, "00000000-0000-0000-0000-000000000000");
    }

    read_sysfs_trimmed("/sys/class/dmi/id/product_serial", serial_buf, serial_sz);
    if (serial_buf[0] == '\0') {
        read_sysfs_trimmed("/sys/class/dmi/id/board_serial", serial_buf, serial_sz);
    }
    if (serial_buf[0] == '\0') {
        snprintf(serial_buf, serial_sz, "UNKNOWN-SERIAL");
    }
}


static void json_escape_str(FILE *out, const char *s) {
    fputc('"', out);
    for (; s && *s; s++) {
        switch (*s) {
            case '"':  fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if ((unsigned char)*s < 0x20) {
                    fprintf(out, "\\u%04x", (unsigned char)*s);
                } else {
                    fputc(*s, out);
                }
                break;
        }
    }
    fputc('"', out);
}

static int extract_progress_pct(const char *progress_str) {
    if (!progress_str) return 0;
    const char *pct = strchr(progress_str, '%');
    if (!pct) return 0;

    const char *start = pct;
    while (start > progress_str && (isdigit((unsigned char)*(start - 1)) || *(start - 1) == '.')) {
        start--;
    }
    if (start == pct) return 0;

    double val = strtod(start, NULL);
    if (val <= 0.0) return 0;
    if (val < 1.0) return 1;
    if (val >= 100.0) return 100;
    return (int)(val + 0.5);
}

static char *build_status_json(size_t *out_len) {
    char hostname[128];
    char uuid[128];
    char serial[128];
    get_host_identity(hostname, sizeof(hostname),
                      uuid, sizeof(uuid),
                      serial, sizeof(serial));

    /* Copy drives[] under the mutex so the TUI thread is never blocked */
    DriveSlot snap[MAX_DRIVES];
    bool use_by_path;
    pthread_mutex_lock(&drives_mutex);
    memcpy(snap, drives, sizeof(snap));
    use_by_path = show_by_path;
    pthread_mutex_unlock(&drives_mutex);

    int wiping_count = 0;
    int ready_ok_count = 0;
    int ready_fail_count = 0;
    int pct_sum = 0;
    int pct_samples = 0;

    for (int i = 0; i < MAX_DRIVES; i++) {
        if (snap[i].state == STATE_STARTING ||
            snap[i].state == STATE_INIT_PRNG ||
            snap[i].state == STATE_WIPING) {
            wiping_count++;
        pct_sum += extract_progress_pct(snap[i].progress);
        pct_samples++;
            } else if (snap[i].state == STATE_COMPLETED) {
                ready_ok_count++;
            } else if (snap[i].state == STATE_FAILED) {
                ready_fail_count++;
            }
    }

    const char *overall_state = "idle";
    if (ready_ok_count > 0 || ready_fail_count > 0) {
        overall_state = "swap";
    } else if (wiping_count > 0) {
        overall_state = "wiping";
    }

    int avg_pct = (pct_samples > 0) ? (pct_sum / pct_samples) : 0;

    char *json_buf = NULL;
    size_t json_sz = 0;
    FILE *mem = open_memstream(&json_buf, &json_sz);
    if (!mem) {
        if (out_len) *out_len = 0;
        return NULL;
    }

    fputs("{\n", mem);
    fputs("  \"service\": \"hotplug_nwipe_manager\",\n", mem);
    fputs("  \"title\": \"ShredOS Parallel Nwipe Manager\",\n", mem);
    fputs("  \"hostname\": ", mem); json_escape_str(mem, hostname); fputs(",\n", mem);
    fputs("  \"uuid\": ", mem); json_escape_str(mem, uuid); fputs(",\n", mem);
    fputs("  \"serial\": ", mem); json_escape_str(mem, serial); fputs(",\n", mem);
    fprintf(mem, "  \"state\": \"%s\",\n", overall_state);
    fprintf(mem, "  \"wipe_progress_pct\": %d,\n", avg_pct);
    fprintf(mem, "  \"drives_wiping\": %d,\n", wiping_count);
    fprintf(mem, "  \"drives_ready_ok\": %d,\n", ready_ok_count);
    fprintf(mem, "  \"drives_ready_failed\": %d,\n", ready_fail_count);
    fprintf(mem, "  \"pdfs_available\": %d,\n", pdf_share_count_unsent(&pdf_ctx, "json"));
    fputs("  \"drives\": [\n", mem);

    bool first_drive = true;
    for (int i = 0; i < MAX_DRIVES; i++) {
        if (snap[i].state == STATE_UNUSED) continue;

        if (!first_drive) {
            fputs(",\n", mem);
        }
        first_drive = false;

        const char *bay_label = (use_by_path && snap[i].by_path[0] != '\0')
        ? snap[i].by_path
        : snap[i].dev_name;

        char status_buf[320];
        if (snap[i].state == STATE_COMPLETED) {
            snprintf(status_buf, sizeof(status_buf), "Ready - Succeeded");
        } else if (snap[i].state == STATE_FAILED) {
            snprintf(status_buf, sizeof(status_buf), "Ready - Failed (exit %d)", snap[i].exit_code);
        } else if (snap[i].progress[0] != '\0') {
            snprintf(status_buf, sizeof(status_buf), "%s", snap[i].progress);
        } else {
            snprintf(status_buf, sizeof(status_buf), "Wiping");
        }

        fputs("    {\n", mem);
        fputs("      \"bay\": ", mem); json_escape_str(mem, bay_label); fputs(",\n", mem);
        fputs("      \"size\": ", mem); json_escape_str(mem, snap[i].size); fputs(",\n", mem);
        fputs("      \"model\": ", mem); json_escape_str(mem, snap[i].model); fputs(",\n", mem);
        fputs("      \"serial\": ", mem); json_escape_str(mem, snap[i].serial); fputs(",\n", mem);
        fputs("      \"status\": ", mem); json_escape_str(mem, status_buf); fputs("\n", mem);
        fputs("    }", mem);
    }

    fputs("\n  ]\n}\n", mem);
    fclose(mem);

    if (out_len) *out_len = json_sz;
    return json_buf;
}

static int open_http_status_socket(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 32) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void send_http_response(int client_fd, int status_code, const char *status_text,
                               const char *content_type, const char *body, size_t body_len) {
    char header[512];
    int hlen = snprintf(
        header,
        sizeof(header),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        status_code,
                        status_text,
                        content_type,
                        body_len
    );

    if (hlen > 0) {
        size_t sent = 0;
        while (sent < (size_t)hlen) {
            ssize_t w = send(client_fd, header + sent, (size_t)hlen - sent, MSG_NOSIGNAL);
            if (w <= 0) break;
            sent += (size_t)w;
        }
    }

    if (body && body_len > 0) {
        size_t sent = 0;
        while (sent < body_len) {
            ssize_t w = send(client_fd, body + sent, body_len - sent, MSG_NOSIGNAL);
            if (w <= 0) break;
            sent += (size_t)w;
        }
    }
}

static void service_http_status(int listen_fd) {
    if (listen_fd < 0) return;

    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            break;
        }

        /* Prevent a stalled client from blocking other HTTP requests */
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        char req_buf[1024];
        ssize_t rlen = recv(client_fd, req_buf, sizeof(req_buf) - 1, 0);
        if (rlen > 0) {
            req_buf[rlen] = '\0';
            char method[16] = {0};
            char path[256] = {0};
            sscanf(req_buf, "%15s %255s", method, path);

            if (pdf_share_handle_http(&pdf_ctx, client_fd, method, path, "json")) {
                close(client_fd);
                continue;
            }

            if (strcmp(method, "GET") != 0) {
                const char *msg = "{\"error\":\"method_not_allowed\"}";
                send_http_response(client_fd, 405, "Method Not Allowed",
                                   "application/json", msg, strlen(msg));
            } else if (strcmp(path, "/api/status") == 0 || strcmp(path, "/") == 0) {
                size_t json_len = 0;
                char *json_body = build_status_json(&json_len);
                if (json_body) {
                    send_http_response(client_fd, 200, "OK",
                                       "application/json", json_body, json_len);
                    free(json_body);
                } else {
                    const char *msg = "{\"error\":\"out_of_memory\"}";
                    send_http_response(client_fd, 500, "Internal Server Error",
                                       "application/json", msg, strlen(msg));
                }
            } else {
                const char *msg = "{\"error\":\"not_found\"}";
                send_http_response(client_fd, 404, "Not Found",
                                   "application/json", msg, strlen(msg));
            }
        }

        close(client_fd);
    }
}

static void *http_server_thread(void *arg) {
    (void)arg;
    struct pollfd pfd = { .fd = g_http_sock, .events = POLLIN };

    while (keep_running) {
        int pr = poll(&pfd, 1, 200); /* Wake every 200 ms to check keep_running */
        if (pr <= 0) continue;
        if (pfd.revents & POLLIN) {
            service_http_status(g_http_sock);
        }
    }
    return NULL;
}

static void check_font_script(void) {
    has_font_script = (access(FONT_TOGGLE_SCRIPT, X_OK) == 0);
}

static void toggle_font_size(void) {
    if (!has_font_script || opt_notui) return;

    /* Temporarily leave ncurses mode so setfont/script output doesn't corrupt the TUI */
    def_prog_mode();
    endwin();

    int rc = system(FONT_TOGGLE_SCRIPT);
    (void)rc;

    /* Restore ncurses and force a full redraw for the new terminal dimensions */
    reset_prog_mode();
    clear();
    refresh();
}

int main(int argc, char **argv) {
    if (geteuid() != 0) {
        fprintf(stderr, "Error: hotplug must be run as root.\n");
        return 1;
    }

    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    parse_kernel_cmdline();
    for (int i = 1; i < argc; i++) {
        int consumed = 0;
        parse_single_token(argv[i], (i + 1 < argc) ? argv[i + 1] : NULL, &consumed);
        i += consumed;
    }

    if (opt_notui && !opt_autonuke) {
        fprintf(stderr, "Error: --notui requires --autonuke. Please pass --autonuke as well.\n");
        return 1;
    }

    time_t t = time(NULL);
    struct tm tm_info;
    localtime_r(&t, &tm_info);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tm_info);

    char cwd[PATH_MAX - 64];
    const char *pdf_dir = "/tmp";
    if (getcwd(cwd, sizeof(cwd)) != NULL && access(cwd, W_OK) == 0) {
        snprintf(log_dir, sizeof(log_dir), "%s/nwipe_batch_%s", cwd, ts);
        pdf_dir = cwd;
    } else {
        snprintf(log_dir, sizeof(log_dir), "/tmp/nwipe_batch_%s", ts);
    }
    mkdir(log_dir, 0755);
    if (pdf_share_init(&pdf_ctx, pdf_dir) != 0) {
        fprintf(stderr, "Warning: pdf_share_init failed for %s: %s\n",
                pdf_dir, strerror(errno));
    }

    detect_protected_disks();
    check_font_script();
    int nl_sock = open_udev_netlink();
    int http_sock = open_http_status_socket(HTTP_STATUS_PORT);
    pthread_t http_tid;
    bool http_thread_started = false;
    if (http_sock < 0) {
        fprintf(stderr, "Warning: could not bind HTTP status port %d: %s\n",
                HTTP_STATUS_PORT, strerror(errno));
    } else {
        g_http_sock = http_sock;
        if (pthread_create(&http_tid, NULL, http_server_thread, NULL) == 0) {
            http_thread_started = true;
        } else {
            fprintf(stderr, "Warning: could not start HTTP server thread: %s\n",
                    strerror(errno));
        }
    }

    if (!opt_notui) {
        initscr();
        raw();
        noecho();
        keypad(stdscr, TRUE);
        curs_set(0);
        init_colors_nwipe();
    } else {
        printf("[hotplug] Headless mode (--notui --autonuke). Logs: %s\n", log_dir);
        fflush(stdout);
    }

    if (opt_autonuke) {
        start_all_available_drives();
    } else {
        step0_startup_countdown();
        if (keep_running) {
            step1_drive_selection(nl_sock);
        }
    }

    if (keep_running) {
        step2_monitor_dashboard(nl_sock);
    }

    if (!opt_notui) {
        int rows, cols;
        getmaxyx(stdscr, rows, cols);
        (void)rows;
        draw_chrome("Stopping active nwipe processes...", "Please wait...");
        draw_box_panel(2, 1, 5, cols - 2, "Shutting Down", false, false, false);
        attron(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
        mvprintw(4, 4, "Terminating any active wipes and cleaning up...");
        attroff(COLOR_PAIR(CP_ACTIVE) | A_BOLD);
        refresh();
    } else {
        printf("[hotplug] Terminating any active wipes and cleaning up...\n");
        fflush(stdout);
    }

    terminate_all_wipes();

    if (http_thread_started) {
        pthread_join(http_tid, NULL);
    }

    if (!opt_notui) {
        endwin();
    }
    if (http_sock >= 0) close(http_sock);
    if (nl_sock >= 0) close(nl_sock);
    printf("Exited cleanly. All running wipes terminated. Logs preserved at: %s\n", log_dir);
    return 0;
}
