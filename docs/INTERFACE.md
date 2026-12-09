# System Architecture & Interface Contract

## 1. Directory Layout
```text
parallel-image-system/
├── Makefile
├── scripts/
│   ├── setup_ubuntu.sh       # Install g++ and make (if needed)
│   └── run_server.sh         # Build and start server on :8080
├── backend/
│   ├── fs/                   # Self-built inode filesystem (simfs) + LRU block cache
│   ├── img/                  # 24-bit BMP parser/writer + grayscale/invert/blur
│   ├── worker/               # Worker process binary / entry (IPC via unix socket)
│   ├── server/               # HTTP/1.1 server, auth, scheduler, fault recovery
│   ├── tools/                # C++17 verify_serial, bench_schedule, e2e_test
│   └── main.cpp
├── frontend/                 # Static web UI served by C++ server at /
│   ├── index.html
│   ├── styles.css
│   └── app.js
└── docs/
    └── INTERFACE.md
```

## 2. Pre-seeded Accounts
| Username | Password | Role |
| :--- | :--- | :--- |
| `user1` | `123456` | `user` |
| `user2` | `123456` | `user` |
| `admin` | `admin123` | `admin` |

## 3. HTTP API Contract (Base URL: `http://localhost:8080`)
All JSON responses use `Content-Type: application/json`.
Authenticated endpoints require header: `Authorization: Bearer <token>`.

### 3.1 Auth
- `POST /api/login`
  - Request: `{"username": "user1", "password": "123456"}`
  - Response `200`: `{"token": "...", "username": "user1", "role": "user"}`
  - Response `401`: `{"error": "invalid credentials"}`

### 3.2 Jobs & Tiles
- `POST /api/jobs` (user or admin)
  - Request:
    ```json
    {
      "filename": "photo.bmp",
      "operation": "grayscale",
      "priority": "normal",
      "tile_rows": 4,
      "tile_cols": 4,
      "demo_delay_ms": 800,
      "image_base64": "<base64-encoded 24-bit uncompressed BMP>"
    }
    ```
    - `operation`: `"grayscale" | "invert" | "blur"`
    - `priority`: `"normal" | "high"`
  - Response `201`: `{"job_id": 1, "status": "queued", "total_tiles": 16}`
  - Response `507`: `{"error": "insufficient simfs space"}` (when free blocks/inodes cannot fit the job)
- `GET /api/jobs`
  - Normal `user`: returns only jobs submitted by `username`.
  - `admin`: returns all jobs.
  - Response `200`:
    ```json
    {
      "jobs": [
        {
          "job_id": 1,
          "owner": "user1",
          "filename": "photo.bmp",
          "operation": "grayscale",
          "priority": "high",
          "status": "running",
          "width": 800,
          "height": 600,
          "tile_rows": 4,
          "tile_cols": 4,
          "total_tiles": 16,
          "completed_tiles": 7,
          "created_at_ms": 1733220000000,
          "finished_at_ms": null
        }
      ]
    }
    ```
- `GET /api/jobs/{job_id}`
  - Normal `user` can only access own job (`403` otherwise); `admin` can access any.
  - Response `200`:
    ```json
    {
      "job": { "...same fields as above..." },
      "tiles": [
        {
          "tile_id": 0,
          "row": 0,
          "col": 0,
          "x": 0,
          "y": 0,
          "w": 200,
          "h": 150,
          "status": "completed",
          "retry_count": 1,
          "current_pid": null,
          "current_attempt_id": 2
        }
      ]
    }
    ```
    - `status`: `"pending" | "running" | "completed"`
- `GET /api/jobs/{job_id}/tiles/{tile_id}/image`
  - Returns `200` with `Content-Type: image/bmp` (the processed tile BMP, once `completed`).
- `GET /api/jobs/{job_id}/result`
  - Returns `200` with `Content-Type: image/bmp` (stitched final image, only when job `status == "completed"`, else `409`).
- `DELETE /api/jobs/{job_id}` (user can delete own job; admin can delete any job; `403` otherwise)
  - Optional query `?created_at_ms=<ms>`: if provided and different from the current job's `created_at_ms`, returns `409` to prevent deleting a reused ID across snapshot restores.
  - Only jobs with `status == "completed"` or `"failed"` may be deleted (`409` if `queued` or `running`).
  - Removes `/jobs/{job_id}/` (input, tiles, meta, output) from SimFS, frees disk blocks and inodes, removes in-memory job, and records a `JOB_DELETE` event.
  - Response `200`: `{"deleted_job_id": 1}`
- `POST /api/jobs/cleanup` (admin only, `403` for normal user)
  - Deletes all jobs currently in `completed` or `failed` status from SimFS and memory, leaving `queued`/`running` jobs untouched, and records `JOB_DELETE` events.
  - Response `200`: `{"deleted_count": 3, "deleted_job_ids": [1, 2, 3]}`
- `GET /api/jobs/{job_id}/tiles/{tile_id}/history`
  - Response `200`:
    ```json
    {
      "job_id": 1,
      "tile_id": 3,
      "attempts": [
        {
          "attempt_id": 1,
          "worker_pid": 12345,
          "enqueued_at_ms": 1733220001000,
          "dispatched_at_ms": 1733220001050,
          "ended_at_ms": 1733220001500,
          "result": "failed_killed"
        },
        {
          "attempt_id": 2,
          "worker_pid": 12399,
          "enqueued_at_ms": 1733220001505,
          "dispatched_at_ms": 1733220001520,
          "ended_at_ms": 1733220002320,
          "result": "completed"
        }
      ]
    }
    ```

### 3.3 Cluster, Queue, Events & Admin Control
- `GET /api/cluster/status` (admin only, `403` for normal user; under `--policy fifo`, all tiles enter `ready_queue.normal` in arrival order)
  - Response `200`:
    ```json
    {
      "ready_queue": {
        "high": [{"job_id": 2, "tile_id": 0, "attempt_id": 1, "enqueued_at_ms": 1733220001200}],
        "normal": [{"job_id": 1, "tile_id": 8, "attempt_id": 1, "enqueued_at_ms": 1733220000100}]
      },
      "workers": [
        {
          "pid": 12345,
          "state": "busy",
          "job_id": 1,
          "tile_id": 3,
          "attempt_id": 1,
          "started_at_ms": 1733220001050
        }
      ],
      "fs_stats": {
        "disk_size_bytes": 67108864,
        "free_blocks": 15200,
        "total_blocks": 16384,
        "cache_capacity": 256,
        "cache_hits": 1024,
        "cache_misses": 128,
        "generation": 12,
        "has_backup": true,
        "backup_valid": true,
        "backup_path": "disk.img.bak",
        "backup_generation": 12,
        "backup_timestamp_ms": 1733220005000
      },
      "policy": "priority"
    }
    ```
- `GET /api/events?since_id=0`
  - Response `200`:
    ```json
    {
      "events": [
        {
          "event_id": 1,
          "timestamp_ms": 1733220001050,
          "type": "DISPATCH",
          "job_id": 1,
          "tile_id": 3,
          "attempt_id": 1,
          "worker_pid": 12345,
          "priority": "normal",
          "message": "Worker 12345 picked tile 3 (attempt 1)"
        }
      ]
    }
    ```
  - `type`: `"JOB_SUBMIT" | "DISPATCH" | "TILE_COMPLETE" | "WORKER_EXIT" | "REQUEUE" | "WORKER_SPAWN" | "JOB_COMPLETE" | "JOB_DELETE" | "FS_BACKUP" | "FS_RESTORE"`
- `POST /api/workers/{pid}/kill` (admin only, `403` for normal user)
  - Sends `SIGKILL` to `pid` (if it is an active managed worker).
  - Response `200`: `{"killed_pid": 12345}`
- `POST /api/fs/backup` (admin only, `403` for normal user)
  - Creates a consistent full-disk snapshot at `<disk_path>.bak` while holding the SimFS lock (atomic temp-write + fsync + rename).
  - Response `200`: `{"backup_path": "disk.img.bak", "size_bytes": 67108864, "generation": 12, "timestamp_ms": 1733220005000}`
- `POST /api/fs/restore` (admin only, `403` for normal user)
  - Validates `<disk_path>.bak` (`404` if not found, `400` if invalid/corrupted), stops active worker tasks, restores disk image & invalidates LRU cache, and reloads jobs from the restored image.
  - Response `200`: `{"restored_from": "disk.img.bak", "generation": 12, "restored_jobs": 2}`
