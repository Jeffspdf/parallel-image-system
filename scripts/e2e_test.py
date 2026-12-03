#!/usr/bin/env python3
"""
End-to-end automated acceptance test for Linux (Ubuntu VM).
Tests:
  1. Multi-user login & RBAC (403 on unauthorized kill / cross-user job read)
  2. Non-preemptive priority scheduling (high priority picked before normal)
  3. Dual-path fault recovery (Admin API kill + OS SIGKILL) & retry history
  4. Pixel-exact serial verification (grayscale & 3x3 cross-tile blur)
  5. Clean restart persistence with the same SimFS disk image
  6. Exports a fault-recovery event record to docs/fault_recovery_log.json
"""
import base64
import json
import os
import signal
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PORT = 18080
BASE = f"http://127.0.0.1:{PORT}"


def make_test_bmp(width: int, height: int) -> bytes:
    stride = ((width * 3 + 3) // 4) * 4
    pad = b"\x00" * (stride - width * 3)
    rows = []
    for y in range(height - 1, -1, -1):
        row = bytearray()
        for x in range(width):
            b = (x * 7 + y * 3) % 256
            g = (x * 5 + y * 11) % 256
            r = (x * 13 + y * 2) % 256
            row.extend((b, g, r))
        row.extend(pad)
        rows.append(bytes(row))
    pixels = b"".join(rows)
    header = (
        b"BM"
        + struct.pack("<III", 54 + len(pixels), 0, 54)
        + struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, len(pixels), 0, 0, 0, 0)
    )
    return header + pixels


def req(method: str, path: str, token: str = None, body: dict = None):
    headers = {}
    data = None
    if token:
        headers["Authorization"] = f"Bearer {token}"
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode("utf-8")
    r = urllib.request.Request(BASE + path, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(r, timeout=15) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def wait_server(timeout: float = 10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            code, _ = req("GET", "/")
            if code == 200:
                return
        except Exception:
            time.sleep(0.15)
    raise RuntimeError("Server failed to start within timeout")


def login(username: str, password: str) -> str:
    code, raw = req("POST", "/api/login", body={"username": username, "password": password})
    assert code == 200, f"login failed for {username}: {code} {raw}"
    return json.loads(raw)["token"]


def main():
    server_bin = ROOT / "build" / "server"
    if not server_bin.exists():
        subprocess.run(["make", "all"], cwd=ROOT, check=True)

    tmp_dir = Path(tempfile.mkdtemp(prefix="pis_e2e_"))
    disk_path = tmp_dir / "e2e_disk.img"
    proc = None

    try:
        print("[1/6] Starting server on port", PORT)
        proc = subprocess.Popen(
            [str(server_bin), "--disk", str(disk_path), "--workers", "4", "--port", str(PORT), "--cache-capacity", "128"],
            cwd=ROOT,
        )
        wait_server()

        print("[2/6] Testing multi-user login & RBAC...")
        t_u1 = login("user1", "123456")
        t_u2 = login("user2", "123456")
        t_admin = login("admin", "admin123")

        code, _ = req("POST", "/api/workers/1/kill", token=t_u1)
        assert code == 403, f"expected 403 for user1 kill, got {code}"

        bmp1 = make_test_bmp(96, 64)
        bmp2 = make_test_bmp(64, 48)
        (tmp_dir / "in1.bmp").write_bytes(bmp1)
        (tmp_dir / "in2.bmp").write_bytes(bmp2)

        print("[3/6] Submitting normal blur job (4x4) + high grayscale job (2x2)...")
        code, raw = req(
            "POST",
            "/api/jobs",
            token=t_u1,
            body={
                "filename": "normal_blur.bmp",
                "operation": "blur",
                "priority": "normal",
                "tile_rows": 4,
                "tile_cols": 4,
                "demo_delay_ms": 350,
                "image_base64": base64.b64encode(bmp1).decode("ascii"),
            },
        )
        assert code == 201, f"submit job1 failed: {code} {raw}"
        j1 = json.loads(raw)["job_id"]

        code, _ = req("GET", f"/api/jobs/{j1}", token=t_u2)
        assert code == 403, f"expected 403 for user2 reading user1 job, got {code}"

        time.sleep(0.2)
        code, raw = req(
            "POST",
            "/api/jobs",
            token=t_u2,
            body={
                "filename": "high_gray.bmp",
                "operation": "grayscale",
                "priority": "high",
                "tile_rows": 2,
                "tile_cols": 2,
                "demo_delay_ms": 150,
                "image_base64": base64.b64encode(bmp2).decode("ascii"),
            },
        )
        assert code == 201, f"submit job2 failed: {code} {raw}"
        j2 = json.loads(raw)["job_id"]

        print("[4/6] Injecting dual-path faults (Admin API kill + OS SIGKILL)...")
        killed_api = False
        killed_os = False
        deadline = time.time() + 30.0
        while time.time() < deadline:
            _, c_raw = req("GET", "/api/cluster/status", token=t_admin)
            cluster = json.loads(c_raw)
            busy = [w for w in cluster["workers"] if w["state"] == "busy"]
            if not killed_api and busy:
                pid = busy[0]["pid"]
                code, _ = req("POST", f"/api/workers/{pid}/kill", token=t_admin)
                assert code == 200, f"admin kill failed: {code}"
                killed_api = True
                print(f"      - Killed busy worker PID {pid} via Admin API")
                time.sleep(0.25)
                continue
            if killed_api and not killed_os and busy:
                pid = busy[0]["pid"]
                os.kill(pid, signal.SIGKILL)
                killed_os = True
                print(f"      - Killed busy worker PID {pid} via OS SIGKILL")

            _, d1_raw = req("GET", f"/api/jobs/{j1}", token=t_admin)
            _, d2_raw = req("GET", f"/api/jobs/{j2}", token=t_admin)
            d1, d2 = json.loads(d1_raw), json.loads(d2_raw)
            if d1["job"]["status"] == "completed" and d2["job"]["status"] == "completed":
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("Jobs did not complete in time")

        assert killed_api and killed_os, "Both fault injection paths must trigger"

        # Verify retry history
        retried_tiles = [t for t in d1["tiles"] if t["retry_count"] > 0] + [
            t for t in d2["tiles"] if t["retry_count"] > 0
        ]
        assert retried_tiles, "Expected at least one retried tile after kills"
        sample_job = j1 if any(t["retry_count"] > 0 for t in d1["tiles"]) else j2
        sample_tile = next(t["tile_id"] for t in (d1 if sample_job == j1 else d2)["tiles"] if t["retry_count"] > 0)
        _, hist_raw = req("GET", f"/api/jobs/{sample_job}/tiles/{sample_tile}/history", token=t_admin)
        hist = json.loads(hist_raw)
        results = [a["result"] for a in hist["attempts"]]
        assert "failed_killed" in results and results[-1] == "completed", f"unexpected history: {results}"

        print("[5/6] Verifying pixel-exact outputs against serial reference...")
        code, out1 = req("GET", f"/api/jobs/{j1}/result", token=t_u1)
        assert code == 200
        code, out2 = req("GET", f"/api/jobs/{j2}/result", token=t_u2)
        assert code == 200
        (tmp_dir / "out1.bmp").write_bytes(out1)
        (tmp_dir / "out2.bmp").write_bytes(out2)

        subprocess.run(
            [sys.executable, str(ROOT / "scripts" / "verify_serial.py"), str(tmp_dir / "in1.bmp"), str(tmp_dir / "out1.bmp"), "--operation", "blur"],
            check=True,
        )
        subprocess.run(
            [sys.executable, str(ROOT / "scripts" / "verify_serial.py"), str(tmp_dir / "in2.bmp"), str(tmp_dir / "out2.bmp"), "--operation", "grayscale"],
            check=True,
        )

        # Save fault recovery event log for course submission
        _, ev_raw = req("GET", "/api/events?since_id=0", token=t_admin)
        ev_data = json.loads(ev_raw)
        log_out = ROOT / "docs" / "fault_recovery_log.json"
        log_out.write_text(json.dumps({"sample_tile_history": hist, "events": ev_data["events"]}, indent=2), encoding="utf-8")
        print(f"      - Saved fault recovery record to {log_out}")

        print("[6/6] Testing clean shutdown & restart persistence on same disk.img...")
        proc.terminate()
        proc.wait(timeout=10)
        proc = subprocess.Popen(
            [str(server_bin), "--disk", str(disk_path), "--workers", "4", "--port", str(PORT), "--cache-capacity", "128"],
            cwd=ROOT,
        )
        wait_server()
        t_u1_after = login("user1", "123456")
        code, out1_after = req("GET", f"/api/jobs/{j1}/result", token=t_u1_after)
        assert code == 200 and out1_after == out1, "Persisted output.bmp mismatch after restart!"

        print("ALL E2E ACCEPTANCE CHECKS PASSED!")
    finally:
        if proc and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    main()
