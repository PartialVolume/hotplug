## HTTP API & PDF Share Reference

`hotplug` includes a lightweight, embedded HTTP/JSON server listening on **port `8080`** (running on a dedicated background `pthread` with per-client `SO_RCVTIMEO` / `SO_SNDTIMEO` timeouts so network or filesystem I/O never blocks the ncurses TUI). It exposes live wipe telemetry and a stateful PDF report retrieval API designed for automated consumers such as Nwipe Monitor.

All responses include `Cache-Control: no-store` and `Connection: close` (one request per TCP connection).

---

### Endpoints

| Method | Path | Description |
| :--- | :--- | :--- |
| `GET` | `/api/status` (or `/`) | Returns host identity, aggregate wipe counters, per-drive status, and `pdfs_available`. |
| `GET` | `/api/pdfs` | Lists all unacknowledged `*.pdf` reports in the active `log_dir` along with file sizes. |
| `GET` | `/api/pdfs/<filename>` | Streams the raw bytes of a specific PDF report. |
| `POST` | `/api/pdfs/<filename>/ack` | Acknowledges receipt of a PDF by creating a 0-byte `.json_sent` marker in `sent/`. |

---

### 1. Live Status — `GET /api/status`

Polled for host-level health, progress, and drive telemetry. Also advertises `pdfs_available`, allowing clients to skip listing PDFs when no reports are waiting.

**Example Response (`200 OK`, `application/json`):**
```json
{
  "service": "hotplug_nwipe_manager",
  "title": "ShredOS Parallel Nwipe Manager",
  "hostname": "shredos-node-01",
  "uuid": "00000000-0000-0000-0000-000000000000",
  "serial": "NODE12345",
  "state": "wiping",
  "wipe_progress_pct": 42,
  "drives_wiping": 1,
  "drives_ready_ok": 0,
  "drives_ready_failed": 0,
  "pdfs_available": 1,
  "drives": [
    {
      "bay": "sda",
      "size": "4.3 GB",
      "model": "ST34342A",
      "serial": "VGD88464",
      "status": "/dev/sda: 42.10% done"
    }
  ]
}
```

* `state`: Overall node state (`idle`, `wiping`, or `swap` when one or more drives have finished and are ready for removal).
* `pdfs_available`: Count of `*.pdf` files in the active `log_dir` that do **not** yet have a `.json_sent` marker in `<log_dir>/sent/`.

---

### 2. List Unsent PDFs — `GET /api/pdfs`

Returns all `*.pdf` files in the active batch directory (`log_dir`) that have not yet been acknowledged via the `json` channel.

**Example Response (`200 OK`, `application/json`):**
```json
{
  "files": [
    {
      "filename": "nwipe_report_2026-12-30-00-33-44_Model_SAMSUNG_HD161HJ_Serial_S0V3J1QP302133_device_sdb.pdf",
      "size": 48120
    }
  ],
  "count": 1
}
```

---

### 3. Download a PDF — `GET /api/pdfs/<filename>`

Streams the requested PDF in 8 KB chunks directly from disk.

**Response Headers (`200 OK`):**
* `Content-Type: application/pdf`
* `Content-Length: <file_size>`
* `X-PDF-Filename: <filename>`
* `Cache-Control: no-store`
* `Connection: close`

**Validation & Errors:**
* `400 Bad Request` (`{"error":"invalid_filename"}`): Filename contains `/`, `..`, or does not end in `.pdf`.
* `404 Not Found` (`{"error":"not_found"}`): File does not exist in `log_dir` or is not a regular file.

---

### 4. Acknowledge Receipt — `POST /api/pdfs/<filename>/ack`

Marks a PDF as safely received by creating a **0-byte marker file** rather than moving or deleting the original PDF:

```text
<log_dir>/sent/<filename>.json_sent
```

This keeps the source PDF in place for independent delivery channels (e.g., `.ftp_sent`, `.usb_sent`). `POST` is strictly required to prevent accidental acknowledgements from browser prefetches or `GET` probes. Send an empty request body.

**Example Response (`200 OK`, `application/json`):**
```json
{"status":"acknowledged","filename":"nwipe_report_2026-12-30-00-33-44_Model_SAMSUNG_HD161HJ_Serial_S0V3J1QP302133_device_sdb.pdf","method":"json"}
```

**Error Responses:**
* `405 Method Not Allowed` (`{"error":"method_not_allowed"}`): Request used a method other than `POST` (e.g., `GET`).
* `400 Bad Request` (`{"error":"invalid_filename"}`): Filename failed validation.
* `404 Not Found` (`{"error":"not_found"}`): The referenced PDF does not exist in `log_dir`.

---

### Recommended Client Fetch Loop

1. Poll `GET /api/status` on your normal monitoring interval.
2. When `pdfs_available > 0`, call `GET /api/pdfs`.
3. For each entry, download the file via `GET /api/pdfs/<filename>`.
4. Verify `bytes_received == size` (and optionally check `%PDF-` / `%%EOF` markers) and flush the file safely to disk.
5. **Only after safe verification**, send `POST /api/pdfs/<filename>/ack` to create the `.json_sent` marker.

---

### Quick CLI Testing (`curl`)

```bash
# 1. Check status and available PDF count
curl -s http://<node-ip>:8080/api/status | grep pdfs_available

# 2. List unsent PDFs
curl -s http://<node-ip>:8080/api/pdfs

# 3. Download a PDF and inspect headers
curl -i -O http://<node-ip>:8080/api/pdfs/<filename>.pdf

# 4. Acknowledge receipt (creates sent/<filename>.pdf.json_sent)
curl -i -X POST http://<node-ip>:8080/api/pdfs/<filename>.pdf/ack

# 5. Verify path traversal protection (expects 400 Bad Request)
curl -i --path-as-is http://<node-ip>:8080/api/pdfs/../../etc/passwd

# 6. Verify method enforcement on /ack (expects 405 Method Not Allowed)
curl -i http://<node-ip>:8080/api/pdfs/<filename>.pdf/ack
```