/*
 * pdf_share.h
 *
 * Self-contained HTTP/JSON API module for advertising, streaming, and
 * acknowledging PDF erasure reports via sent/<filename>.<method>_sent markers.
 *
 * Portable between hotplug and nwipe (no ncurses or DriveSlot dependencies).
 */

#ifndef PDF_SHARE_H
#define PDF_SHARE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char pdf_dir[512];   /* Directory containing *.pdf reports */
    char sent_dir[512];  /* Marker directory, e.g. <pdf_dir>/sent */
} PdfShareCtx;

/*
 * Initialize context and ensure sent_dir exists (creates it with 0755 if needed).
 * Returns 0 on success, -1 on error (errno set).
 */
int pdf_share_init(PdfShareCtx *ctx, const char *pdf_dir);

/*
 * Count *.pdf files in pdf_dir that do not have a .<method>_sent marker in sent_dir.
 * Example: method = "json" checks for <sent_dir>/<file>.pdf.json_sent
 */
int pdf_share_count_unsent(const PdfShareCtx *ctx, const char *method);

/*
 * Build JSON body for GET /api/pdfs listing all unsent PDFs for <method>.
 * Caller must free() the returned buffer.
 */
char *pdf_share_build_list_json(const PdfShareCtx *ctx,
                                const char *method,
                                size_t *out_len);

/*
 * Validate filename (no '/', no '..', must end in ".pdf") and open for reading.
 * Returns file descriptor (>= 0) on success, or -1 on error.
 */
int pdf_share_open_file(const PdfShareCtx *ctx,
                        const char *filename,
                        size_t *out_size);

/*
 * Create 0-byte marker file <sent_dir>/<filename>.<method>_sent.
 * Returns 0 on success, -1 on error.
 */
int pdf_share_mark_sent(const PdfShareCtx *ctx,
                        const char *filename,
                        const char *method);

/*
 * HTTP router hook for /api/pdfs routes:
 *   GET  /api/pdfs                  -> JSON list of unsent PDFs
 *   GET  /api/pdfs/<filename>       -> raw PDF stream
 *   POST /api/pdfs/<filename>/ack   -> create .<method>_sent marker
 *
 * Returns true if the request path matched /api/pdfs and a response was sent.
 * Returns false if the caller should handle the route (e.g. /api/status).
 */
bool pdf_share_handle_http(const PdfShareCtx *ctx,
                           int client_fd,
                           const char *http_method,
                           const char *path,
                           const char *ack_method);

#endif /* PDF_SHARE_H */