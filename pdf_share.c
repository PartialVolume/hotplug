/*
 * pdf_share.c
 *
 * Self-contained HTTP/JSON API module for advertising, streaming, and
 * acknowledging PDF erasure reports using empty marker files in a `sent/`
 * subdirectory.
 *
 * Design goals:
 *   1. Zero coupling to hotplug.c globals (no ncurses, DriveSlot, or log_dir),
 *      so this file + pdf_share.h can be compiled directly into nwipe as well.
 *   2. Original PDFs are never moved or renamed. Instead, each delivery channel
 *      (http/json, ftp, usb) records its own completion with a 0-byte marker:
 *          <pdf_dir>/sent/<filename>.<method>_sent
 *      For example, acknowledging via the HTTP/JSON monitor creates:
 *          <pdf_dir>/sent/nwipe_report_...pdf.json_sent
 *      This allows USB/FTP/HTTP to operate independently and retry safely
 *      after network failures.
 *   3. Streaming reads in 8 KB stack chunks so serving many simultaneous
 *      drives does not spike RAM usage.
 */

#define _GNU_SOURCE  /* Required for open_memstream() and strcasecmp() */
#include "pdf_share.h"

#include <dirent.h>     /* opendir(), readdir(), closedir() */
#include <errno.h>      /* errno, EINVAL, ENAMETOOLONG, EEXIST, ENOENT */
#include <fcntl.h>      /* open(), O_RDONLY, O_CREAT, O_WRONLY */
#include <stdio.h>      /* snprintf(), open_memstream(), fputs(), fprintf() */
#include <stdlib.h>     /* free() */
#include <string.h>     /* strcmp(), strncmp(), strlen(), strchr(), strstr(), memcpy() */
#include <sys/socket.h> /* send(), MSG_NOSIGNAL */
#include <sys/stat.h>   /* mkdir(), stat(), fstat(), S_ISREG */
#include <unistd.h>     /* access(), read(), close() */

/* ============================================================================
 * Internal Helper Functions
 * ============================================================================ */

/*
 * is_valid_pdf_filename()
 *
 * Security guard against path traversal and unexpected file types.
 * Rejects:
 *   - NULL or empty strings
 *   - Any '/' character (prevents accessing subdirectories like "../" or "sent/")
 *   - Any ".." sequence (extra defense-in-depth against traversal)
 *   - Names too short to contain at least "a.pdf" (length < 5)
 *   - Names that do not end in ".pdf" (case-insensitive)
 *
 * Because this check is run on every filename from both HTTP URLs and
 * directory scans, temporary files (e.g. ".pdf.tmp") are automatically ignored.
 */
static bool is_valid_pdf_filename(const char *name) {
    if (!name || name[0] == '\0') return false;
    if (strchr(name, '/') != NULL) return false;
    if (strstr(name, "..") != NULL) return false;

    size_t len = strlen(name);
    if (len < 5) return false;
    return (strcasecmp(name + len - 4, ".pdf") == 0);
}

/*
 * has_sent_marker()
 *
 * Checks whether a 0-byte marker file already exists for a given delivery
 * method (e.g. method = "json" checks for "<sent_dir>/<filename>.json_sent").
 *
 * Returns true if the marker exists (already acknowledged), false otherwise.
 * If the combined path would overflow the 1024-byte buffer, returns false.
 */
static bool has_sent_marker(const PdfShareCtx *ctx,
                            const char *filename,
                            const char *method) {
    char marker[1024];
    int n = snprintf(marker, sizeof(marker), "%s/%s.%s_sent",
                     ctx->sent_dir, filename, method);
    if (n < 0 || (size_t)n >= sizeof(marker)) return false;

    /* access(..., F_OK) returns 0 if the file exists without opening it */
    return (access(marker, F_OK) == 0);
}

/*
 * send_all()
 *
 * Loops send() until all `len` bytes are transmitted or an error/disconnect
 * occurs. Passing MSG_NOSIGNAL prevents the kernel from killing the process
 * with SIGPIPE if the remote monitor closes the socket mid-transfer.
 */
static void send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (w <= 0) break;  /* Peer disconnected or socket error */
        sent += (size_t)w;
    }
}

/*
 * send_json()
 *
 * Formats and sends a complete HTTP/1.1 JSON response with:
 *   - Cache-Control: no-store (ensures monitors never get stale counts/lists)
 *   - Connection: close       (matches hotplug's one-request-per-socket loop)
 */
static void send_json(int client_fd, int code, const char *text,
                      const char *body, size_t body_len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        code, text, body_len);
    if (hlen > 0) send_all(client_fd, hdr, (size_t)hlen);
    if (body && body_len > 0) send_all(client_fd, body, body_len);
}

/*
 * json_escape()
 *
 * Writes `s` as a properly quoted and escaped JSON string to stream `out`.
 * Handles quotes, backslashes, control characters, and standard whitespace
 * so unusual drive model/serial characters in a PDF filename cannot break
 * JSON parsing on the monitor side.
 */
static void json_escape(FILE *out, const char *s) {
    fputc('"', out);
    for (; s && *s; s++) {
        switch (*s) {
            case '"':  fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\n': fputs("\\n", out);  break;
            case '\r': fputs("\\r", out);  break;
            case '\t': fputs("\\t", out);  break;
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

/* ============================================================================
 * Public API Implementation
 * ============================================================================ */

/*
 * pdf_share_init()
 *
 * Configures the PdfShareCtx with the directory containing PDF reports and
 * derives `<pdf_dir>/sent` as the marker directory. Creates `sent/` if it
 * does not already exist (ignoring EEXIST).
 *
 * Returns 0 on success, -1 on error (with errno set).
 */
int pdf_share_init(PdfShareCtx *ctx, const char *pdf_dir) {
    if (!ctx || !pdf_dir || pdf_dir[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    int n1 = snprintf(ctx->pdf_dir, sizeof(ctx->pdf_dir), "%s", pdf_dir);
    int n2 = snprintf(ctx->sent_dir, sizeof(ctx->sent_dir), "%s/sent", pdf_dir);
    if (n1 < 0 || (size_t)n1 >= sizeof(ctx->pdf_dir) ||
        n2 < 0 || (size_t)n2 >= sizeof(ctx->sent_dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (mkdir(ctx->sent_dir, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

/*
 * pdf_share_count_unsent()
 *
 * Scans `ctx->pdf_dir` and counts every valid `*.pdf` file that does NOT yet
 * have a matching `<sent_dir>/<filename>.<method>_sent` marker file.
 *
 * Intended to be called when building `/api/status` so the monitor can see
 * `pdfs_available` without requesting the full filename list every second.
 */
int pdf_share_count_unsent(const PdfShareCtx *ctx, const char *method) {
    if (!ctx || !method) return 0;

    DIR *d = opendir(ctx->pdf_dir);
    if (!d) return 0;

    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!is_valid_pdf_filename(de->d_name)) continue;
        if (!has_sent_marker(ctx, de->d_name, method)) {
            count++;
        }
    }

    closedir(d);
    return count;
}

/*
 * pdf_share_build_list_json()
 *
 * Builds the dynamically allocated JSON response body for `GET /api/pdfs`:
 *   {
 *     "files": [
 *       { "filename": "nwipe_report_...pdf", "size": 48120 }
 *     ],
 *     "count": 1
 *   }
 *
 * Uses open_memstream() so the buffer grows automatically even if 50+ drives
 * finish simultaneously. The caller is responsible for calling free() on the
 * returned pointer.
 */
char *pdf_share_build_list_json(const PdfShareCtx *ctx,
                                const char *method,
                                size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!ctx || !method) return NULL;

    char *buf = NULL;
    size_t sz = 0;
    FILE *mem = open_memstream(&buf, &sz);
    if (!mem) return NULL;

    int count = 0;
    DIR *d = opendir(ctx->pdf_dir);

    fputs("{\n  \"files\": [\n", mem);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!is_valid_pdf_filename(de->d_name)) continue;
            if (has_sent_marker(ctx, de->d_name, method)) continue;

            /* Stat the file to get its exact byte size and ensure it is a regular file */
            char fullpath[1024];
            struct stat st;
            snprintf(fullpath, sizeof(fullpath), "%s/%s", ctx->pdf_dir, de->d_name);
            if (stat(fullpath, &st) != 0 || !S_ISREG(st.st_mode)) continue;

            if (count > 0) fputs(",\n", mem);
            fputs("    { \"filename\": ", mem);
            json_escape(mem, de->d_name);
            fprintf(mem, ", \"size\": %lld }", (long long)st.st_size);
            count++;
        }
        closedir(d);
    }
    fprintf(mem, "\n  ],\n  \"count\": %d\n}\n", count);
    fclose(mem);

    if (out_len) *out_len = sz;
    return buf;
}

/*
 * pdf_share_open_file()
 *
 * Validates `filename`, opens `<pdf_dir>/<filename>` read-only, verifies it
 * is a regular file via fstat() (avoiding TOCTOU races), and optionally stores
 * its byte size in `*out_size` for the HTTP Content-Length header.
 *
 * Returns a valid file descriptor (>= 0) on success, or -1 on error.
 */
int pdf_share_open_file(const PdfShareCtx *ctx,
                        const char *filename,
                        size_t *out_size) {
    if (!ctx || !is_valid_pdf_filename(filename)) {
        errno = EINVAL;
        return -1;
    }

    char fullpath[1024];
    int n = snprintf(fullpath, sizeof(fullpath), "%s/%s", ctx->pdf_dir, filename);
    if (n < 0 || (size_t)n >= sizeof(fullpath)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    int fd = open(fullpath, O_RDONLY);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        errno = ENOENT;
        return -1;
    }

    if (out_size) *out_size = (size_t)st.st_size;
    return fd;
}

/*
 * pdf_share_mark_sent()
 *
 * Records successful delivery of `filename` over `method` by creating an empty
 * (0-byte) marker file at `<sent_dir>/<filename>.<method>_sent`.
 *
 * Verifies the source PDF actually exists first so a bogus ACK request cannot
 * litter `sent/` with orphan marker files.
 *
 * Returns 0 on success, -1 on error (with errno set).
 */
int pdf_share_mark_sent(const PdfShareCtx *ctx,
                        const char *filename,
                        const char *method) {
    if (!ctx || !method || !is_valid_pdf_filename(filename)) {
        errno = EINVAL;
        return -1;
    }

    /* Confirm the source PDF exists before creating a marker */
    char pdf_path[1024];
    int np = snprintf(pdf_path, sizeof(pdf_path), "%s/%s", ctx->pdf_dir, filename);
    if (np < 0 || (size_t)np >= sizeof(pdf_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (access(pdf_path, F_OK) != 0) {
        return -1;
    }

    char marker_path[1024];
    int nm = snprintf(marker_path, sizeof(marker_path), "%s/%s.%s_sent",
                      ctx->sent_dir, filename, method);
    if (nm < 0 || (size_t)nm >= sizeof(marker_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    /* O_CREAT | O_WRONLY creates an empty file if missing, or opens it if already present */
    int fd = open(marker_path, O_CREAT | O_WRONLY, 0644);
    if (fd < 0) return -1;
    close(fd);
    return 0;
}

/*
 * pdf_share_handle_http()
 *
 * Single drop-in HTTP router for all `/api/pdfs` endpoints:
 *   1. GET  /api/pdfs                 -> JSON list of unsent PDFs
 *   2. POST /api/pdfs/<filename>/ack  -> Create .<ack_method>_sent marker
 *   3. GET  /api/pdfs/<filename>      -> Stream raw PDF bytes
 *
 * Returns:
 *   true  - Request matched `/api/pdfs` or `/api/pdfs/...` and a response
 *           has already been sent to `client_fd`.
 *   false - Path is unrelated (e.g. `/api/status`); caller should handle it.
 */
bool pdf_share_handle_http(const PdfShareCtx *ctx,
                           int client_fd,
                           const char *http_method,
                           const char *path,
                           const char *ack_method) {
    if (!ctx || !http_method || !path || !ack_method) return false;

    /* --- Route 1: GET /api/pdfs (list all unsent PDFs) --- */
    if (strcmp(path, "/api/pdfs") == 0) {
        if (strcmp(http_method, "GET") != 0) {
            const char *msg = "{\"error\":\"method_not_allowed\"}";
            send_json(client_fd, 405, "Method Not Allowed", msg, strlen(msg));
            return true;
        }
        size_t len = 0;
        char *body = pdf_share_build_list_json(ctx, ack_method, &len);
        if (!body) {
            const char *msg = "{\"error\":\"out_of_memory\"}";
            send_json(client_fd, 500, "Internal Server Error", msg, strlen(msg));
            return true;
        }
        send_json(client_fd, 200, "OK", body, len);
        free(body);
        return true;
    }

    /* Any other route we own must start with "/api/pdfs/" */
    const char *prefix = "/api/pdfs/";
    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        return false;
    }

    const char *rest = path + strlen(prefix);
    size_t rest_len = strlen(rest);

    /* --- Route 2: POST /api/pdfs/<filename>/ack (acknowledge receipt) --- */
    if (rest_len > 4 && strcmp(rest + rest_len - 4, "/ack") == 0) {
        if (strcmp(http_method, "POST") != 0) {
            const char *msg = "{\"error\":\"method_not_allowed\"}";
            send_json(client_fd, 405, "Method Not Allowed", msg, strlen(msg));
            return true;
        }

        /* Extract <filename> by stripping the trailing "/ack" */
        char filename[512];
        size_t fn_len = rest_len - 4;
        if (fn_len == 0 || fn_len >= sizeof(filename)) {
            const char *msg = "{\"error\":\"invalid_filename\"}";
            send_json(client_fd, 400, "Bad Request", msg, strlen(msg));
            return true;
        }
        memcpy(filename, rest, fn_len);
        filename[fn_len] = '\0';

        if (!is_valid_pdf_filename(filename)) {
            const char *msg = "{\"error\":\"invalid_filename\"}";
            send_json(client_fd, 400, "Bad Request", msg, strlen(msg));
            return true;
        }

        if (pdf_share_mark_sent(ctx, filename, ack_method) != 0) {
            const char *msg = "{\"error\":\"not_found\"}";
            send_json(client_fd, 404, "Not Found", msg, strlen(msg));
            return true;
        }

        char resp[768];
        int rlen = snprintf(resp, sizeof(resp),
                            "{\"status\":\"acknowledged\",\"filename\":\"%s\",\"method\":\"%s\"}\n",
                            filename, ack_method);
        send_json(client_fd, 200, "OK", resp, (size_t)rlen);
        return true;
    }

    /* --- Route 3: GET /api/pdfs/<filename> (download raw PDF) --- */
    if (strcmp(http_method, "GET") != 0) {
        const char *msg = "{\"error\":\"method_not_allowed\"}";
        send_json(client_fd, 405, "Method Not Allowed", msg, strlen(msg));
        return true;
    }

    if (!is_valid_pdf_filename(rest)) {
        const char *msg = "{\"error\":\"invalid_filename\"}";
        send_json(client_fd, 400, "Bad Request", msg, strlen(msg));
        return true;
    }

    size_t file_sz = 0;
    int fd = pdf_share_open_file(ctx, rest, &file_sz);
    if (fd < 0) {
        const char *msg = "{\"error\":\"not_found\"}";
        send_json(client_fd, 404, "Not Found", msg, strlen(msg));
        return true;
    }

    /* Send HTTP headers with exact Content-Length so the monitor can verify receipt */
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: application/pdf\r\n"
                        "Content-Length: %zu\r\n"
                        "X-PDF-Filename: %s\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        file_sz, rest);
    if (hlen > 0) send_all(client_fd, hdr, (size_t)hlen);

    /* Stream the PDF in 8 KB chunks to avoid heap allocation for large reports */
    char chunk[8192];
    ssize_t nread;
    while ((nread = read(fd, chunk, sizeof(chunk))) > 0) {
        send_all(client_fd, chunk, (size_t)nread);
    }
    close(fd);
    return true;
}