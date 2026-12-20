"""Automated LAN + FTP release checks for BTAudio4.

Covers the automatable items from CHECKLIST.md without modifying real device
profiles unexpectedly or locking the PS4 into Local-only mode:
  1. Web UI loads and matches /api/status & /api/version
  2. Saved profiles schema, 404 guards, and active-profile EQ round-trip
  3. LAN security (control header, PIN mode lock/reject/unlock, safe restore)
  4. FTP log scan for /data/bta_audio/app.log and worker.log

Usage:
  python tools/verify_release.py --host <PS4_IP>
  python tools/verify_release.py --host <PS4_IP> --skip-logs
  python tools/verify_release.py --host <PS4_IP> --expect-local-only
"""
import argparse
import ftplib
import http.client
import io
import json
from pathlib import Path
import re
import sys
import time


CHECKLIST_PATH = Path(__file__).resolve().parent.parent / "CHECKLIST.md"
VERSION_HEADER_PATH = Path(__file__).resolve().parent.parent / "src/common/version.h"

CHECKLIST_TEMPLATE = (
    "- [ ] **Launch & `L2` reload** — payload starts cleanly, unloads, and restarts with no hang\n"
    "- [ ] **Connect & game audio** — pairs/connects and plays clearly with no noticeable stutter or dropouts\n"
    "- [ ] **Volume `>100%` & AVRCP** — `0–150%` has no harsh clipping, jumps, or dead mute\n"
    "- [ ] **EQ / DSP & presets** — toggling EQ, Bass boost, Night mode, Mono, Balance, and `TouchPad` presets causes no crackle or drop\n"
    "- [ ] **Saved profiles** — per-device volume, preset, EQ, and Joint stereo restore after reconnect/forget\n"
    "- [ ] **LAN security** — `Local-only` blocks PC (PS4 app still works); `PIN` rejects wrong PIN and unlocks right one\n"
    "- [ ] **Web UI sync** — all 4 tabs load and match PS4 app state\n"
    "- [ ] **Clean `Circle` exit** — no `CE-34878-0`, audio keeps playing\n"
    "- [ ] **Logs & `R2` update** — no errors in `app.log` / `worker.log` (`R2` downloads if testing a release)\n"
)

EXPECTED_TABS = ("tab-audio", "tab-devices", "tab-eq", "tab-settings")
LOG_ERROR_RE = re.compile(
    r"(?:\bERR\b(?!=\d)|\bfailed=[1-9]\d*\b|\bCE-\d{5}-\d\b|\bcrash(?:ed)?\b|\bsegfault\b|\bsigsys\b|\bfailed\b(?!\s*=))",
    re.IGNORECASE,
)
DEFAULT_TEST_PIN = "7391"


class Reporter:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.skipped = 0
        self._current_group = None
        self.groups = {}

    def group(self, key):
        self._current_group = key

    def _record(self, outcome):
        if self._current_group is None:
            return
        state = self.groups.setdefault(self._current_group, {"passed": 0, "failed": 0})
        state[outcome] += 1

    def ok(self, name, detail=""):
        self.passed += 1
        self._record("passed")
        suffix = f" — {detail}" if detail else ""
        print(f"[PASS] {name}{suffix}")

    def fail(self, name, detail=""):
        self.failed += 1
        self._record("failed")
        suffix = f" — {detail}" if detail else ""
        print(f"[FAIL] {name}{suffix}")

    def skip(self, name, detail=""):
        self.skipped += 1
        suffix = f" — {detail}" if detail else ""
        print(f"[SKIP] {name}{suffix}")

    def summary(self):
        print(
            f"\nSummary: {self.passed} passed, {self.failed} failed, {self.skipped} skipped"
        )
        return 0 if self.failed == 0 else 1


def read_local_version():
    if not VERSION_HEADER_PATH.is_file():
        return None
    text = VERSION_HEADER_PATH.read_text(encoding="utf-8", errors="replace")
    match = re.search(r'#define\s+BTA_VERSION\s+"([^"]+)"', text)
    return match.group(1) if match else None


def update_checklist(path, version, groups, preserve_fail=False):
    if not version:
        print("\n[CHECKLIST] Skipped — could not determine running version.")
        return
    if not path.is_file():
        print(f"\n[CHECKLIST] Skipped — {path} not found.")
        return

    raw = path.read_text(encoding="utf-8")
    newline = "\r\n" if "\r\n" in raw else "\n"
    text = raw.replace("\r\n", "\n")

    heading_re = re.compile(rf"^## \[v{re.escape(version)}\].*$", re.MULTILINE)
    added_section = False
    match = heading_re.search(text)
    if not match:
        new_section = f"## [v{version}]\n\n{CHECKLIST_TEMPLATE}\n"
        sep_match = re.search(r"^---\s*\n+", text, re.MULTILINE)
        if sep_match:
            pos = sep_match.end()
            text = text[:pos] + new_section + text[pos:]
        else:
            if text and not text.endswith("\n"):
                text += "\n"
            text += "\n" + new_section
        added_section = True
        match = heading_re.search(text)

    sec_start = match.end()
    next_heading = re.search(r"^## ", text[sec_start:], re.MULTILINE)
    sec_end = sec_start + next_heading.start() if next_heading else len(text)
    section = text[sec_start:sec_end]

    updated = []
    for label, counts in groups.items():
        if counts["failed"] > 0:
            mark = "-"
        elif counts["passed"] > 0:
            mark = "x"
        else:
            continue

        row_re = re.compile(rf"^(- \[)([ x-])(\] \*\*{re.escape(label)}\*\*)", re.MULTILINE)
        row_match = row_re.search(section)
        if not row_match:
            continue
        existing = row_match.group(2)
        if preserve_fail and existing == "-" and mark == "x":
            continue
        section = section[: row_match.start(2)] + mark + section[row_match.end(2) :]
        updated.append(f"{label}=[{mark}]")

    text = text[:sec_start] + section + text[sec_end:]
    if newline != "\n":
        text = text.replace("\n", newline)
    path.write_text(text, encoding="utf-8", newline="")

    action = f"Added [v{version}] and updated" if added_section else f"Updated [v{version}]"
    detail = ", ".join(updated) if updated else "no rows changed"
    print(f"\n[CHECKLIST] {action}: {detail}")


def request(host, port, method, path, headers=None, timeout=6):
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        hdrs = dict(headers or {})
        conn.request(method, path, headers=hdrs)
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", errors="replace")
        return resp.status, body
    finally:
        conn.close()


def post_ctrl(host, port, path, pin=None, timeout=6):
    headers = {"X-BTA-Control": "1"}
    if pin is not None:
        headers["X-BTA-Pin"] = pin
    return request(host, port, "POST", path, headers=headers, timeout=timeout)


def get_json(host, port, path, pin=None, timeout=6):
    headers = {"X-BTA-Pin": pin} if pin is not None else {}
    code, body = request(host, port, "GET", path, headers=headers, timeout=timeout)
    data = None
    if code == 200:
        data = json.loads(body)
    return code, data, body


def norm_mac(mac):
    return (mac or "").replace(":", "").replace("-", "").upper()


def check_local_only(host, port, rep):
    rep.group("LAN security")
    code, body = request(host, port, "GET", "/api/auth/status")
    if code == 403:
        rep.ok("Local-only blocks /api/auth/status", "HTTP 403")
    else:
        rep.fail("Local-only blocks /api/auth/status", f"expected 403, got {code}: {body[:80]}")

    code, body = request(host, port, "GET", "/api/status")
    if code == 403:
        rep.ok("Local-only blocks /api/status", "HTTP 403")
    else:
        rep.fail("Local-only blocks /api/status", f"expected 403, got {code}: {body[:80]}")


def check_web_ui(host, port, pin, rep):
    rep.group("Web UI sync")
    headers = {"X-BTA-Pin": pin} if pin is not None else {}
    code, html = request(host, port, "GET", "/", headers=headers)
    if code != 200:
        rep.fail("Web UI loads", f"HTTP {code}")
        return None

    missing_tabs = [tab for tab in EXPECTED_TABS if f'id="{tab}"' not in html]
    if missing_tabs:
        rep.fail("Web UI tabs present", f"missing: {', '.join(missing_tabs)}")
    else:
        rep.ok("Web UI tabs present", "4/4 tabs found")

    v_code, v_data, _ = get_json(host, port, "/api/version", pin=pin)
    s_code, s_data, _ = get_json(host, port, "/api/status", pin=pin)
    if v_code != 200 or s_code != 200 or not v_data or not s_data:
        rep.fail("Status & version APIs", f"version={v_code}, status={s_code}")
        return None

    ver = v_data.get("version", "")
    if ver and ver == s_data.get("version"):
        rep.ok("API version matches status", f"v{ver}")
    else:
        rep.fail("API version matches status", f"version={ver!r}, status={s_data.get('version')!r}")

    if ver and (f'id="hdr-version">{ver}<' in html or f"APP_VERSION='{ver}'" in html or f"v{ver}" in html):
        rep.ok("Web UI displays matching version", f"v{ver}")
    else:
        rep.fail("Web UI displays matching version", f"v{ver} not found in HTML")

    return s_data


def check_profiles(host, port, pin, status, forget_mac, rep):
    rep.group("Saved profiles")
    profiles = status.get("profiles")
    if not isinstance(profiles, list):
        rep.fail("Profiles list schema", f"expected list, got {type(profiles).__name__}")
        return
    rep.ok("Profiles list schema", f"{len(profiles)} saved profile(s)")

    fake_mac = "000000000000"
    code, _ = post_ctrl(host, port, f"/api/profile/select/{fake_mac}", pin=pin)
    if code == 404:
        rep.ok("Profile select invalid MAC rejected", "HTTP 404")
    else:
        rep.fail("Profile select invalid MAC rejected", f"expected 404, got {code}")

    code, _ = post_ctrl(host, port, f"/api/profile/forget/{fake_mac}", pin=pin)
    if code == 404:
        rep.ok("Profile forget invalid MAC rejected", "HTTP 404")
    else:
        rep.fail("Profile forget invalid MAC rejected", f"expected 404, got {code}")

    selected_mac = norm_mac(status.get("selected"))
    active_prof = next((p for p in profiles if norm_mac(p.get("address")) == selected_mac), None)
    if selected_mac and selected_mac != fake_mac and active_prof is not None:
        orig_bass = int(status.get("eq_bass", 0))
        test_bass = orig_bass - 1 if orig_bass >= 12 else orig_bass + 1
        try:
            code, body = post_ctrl(host, port, f"/api/eq/bass/{test_bass}", pin=pin)
            if code != 200:
                rep.fail("Active profile EQ save", f"HTTP {code}: {body[:80]}")
            else:
                _, after, _ = get_json(host, port, "/api/status", pin=pin)
                after_prof = next(
                    (
                        p
                        for p in (after or {}).get("profiles", [])
                        if norm_mac(p.get("address")) == selected_mac
                    ),
                    None,
                )
                if after and after.get("eq_bass") == test_bass and after_prof and after_prof.get("eq_bass") == test_bass:
                    rep.ok("Active profile EQ save/sync", f"eq_bass {orig_bass} -> {test_bass}")
                else:
                    rep.fail("Active profile EQ save/sync", "status or profile did not update")
        finally:
            r_code, _ = post_ctrl(host, port, f"/api/eq/bass/{orig_bass}", pin=pin)
            if r_code == 200:
                rep.ok("Active profile EQ restored", f"eq_bass -> {orig_bass}")
            else:
                rep.fail("Active profile EQ restored", f"HTTP {r_code} restoring {orig_bass}")
    else:
        rep.skip("Active profile EQ save/sync", "no active saved profile selected")

    if forget_mac:
        target = norm_mac(forget_mac)
        code, body = post_ctrl(host, port, f"/api/profile/forget/{target}", pin=pin)
        if code == 200:
            _, after, _ = get_json(host, port, "/api/status", pin=pin)
            still_there = any(
                norm_mac(p.get("address")) == target for p in (after or {}).get("profiles", [])
            )
            if not still_there:
                rep.ok("Profile forget requested MAC", target)
            else:
                rep.fail("Profile forget requested MAC", f"{target} still present after 200")
        else:
            rep.fail("Profile forget requested MAC", f"HTTP {code}: {body[:80]}")
    else:
        rep.skip("Profile forget real MAC", "pass --forget-mac <MAC> to test deleting an inactive profile")


def check_security(host, port, user_pin, status, rep):
    rep.group("LAN security")
    code, auth, body = get_json(host, port, "/api/auth/status")
    if code != 200 or not auth:
        rep.fail("Auth status endpoint", f"HTTP {code}: {body[:80]}")
        return
    rep.ok("Auth status endpoint", f"sec_mode={auth.get('sec_mode')}, pin_required={auth.get('pin_required')}")

    # Control header check (only meaningful while unlocked or authenticated).
    ctrl_headers = {"X-BTA-Pin": user_pin} if user_pin else {}
    code, _ = request(host, port, "POST", "/api/auth/check", headers=ctrl_headers)
    if code == 403:
        rep.ok("POST without X-BTA-Control rejected", "HTTP 403")
    else:
        rep.fail("POST without X-BTA-Control rejected", f"expected 403, got {code}")

    if auth.get("sec_mode") == 1 and not user_pin:
        rep.skip("PIN lock/unlock test", "PIN mode is already enabled; pass --pin <PIN> to test it")
        return

    if status and status.get("sec_pin_set") and auth.get("sec_mode") == 0 and not user_pin:
        rep.skip("PIN lock/unlock test", "a saved PIN exists while mode is off; pass --pin <PIN> to avoid overwriting it")
        return

    test_pin = user_pin or DEFAULT_TEST_PIN
    wrong_pin = "0000" if test_pin != "0000" else "9999"
    pin_was_already_on = auth.get("sec_mode") == 1
    had_saved_pin = bool(status and status.get("sec_pin_set"))
    created_temp_pin = False

    try:
        if not pin_was_already_on:
            c1, b1 = post_ctrl(host, port, f"/api/security/pin/{test_pin}")
            c2, b2 = post_ctrl(host, port, "/api/security/mode/1")
            if c1 != 200 or c2 != 200:
                rep.fail("Enable temporary PIN mode", f"pin={c1} ({b1[:40]}), mode={c2} ({b2[:40]})")
                return
            created_temp_pin = True

        # Unauthenticated /api/status must return 401.
        code, _ = request(host, port, "GET", "/api/status")
        if code == 401:
            rep.ok("PIN mode blocks /api/status without PIN", "HTTP 401")
        else:
            rep.fail("PIN mode blocks /api/status without PIN", f"expected 401, got {code}")

        # Single wrong PIN attempt (well below the 5-attempt lockout threshold).
        code, _ = post_ctrl(host, port, "/api/auth/check", pin=wrong_pin)
        if code == 401:
            rep.ok("PIN check rejects wrong PIN", "HTTP 401")
        else:
            rep.fail("PIN check rejects wrong PIN", f"expected 401, got {code}")

        # Right PIN unlocks both /api/auth/check and /api/status.
        code, _ = post_ctrl(host, port, "/api/auth/check", pin=test_pin)
        s_code, _, _ = get_json(host, port, "/api/status", pin=test_pin)
        if code == 200 and s_code == 200:
            rep.ok("PIN check unlocks right PIN", "check=200, status=200")
        else:
            rep.fail("PIN check unlocks right PIN", f"check={code}, status={s_code}")

        # Root HTML remains reachable so the login modal can load.
        r_code, _ = request(host, port, "GET", "/")
        if r_code == 200:
            rep.ok("Web UI root reachable while PIN-locked", "HTTP 200")
        else:
            rep.fail("Web UI root reachable while PIN-locked", f"expected 200, got {r_code}")
    finally:
        if created_temp_pin:
            if had_saved_pin:
                c_restore, _ = post_ctrl(host, port, "/api/security/mode/0", pin=test_pin)
            else:
                c_restore, _ = post_ctrl(host, port, "/api/security/pin-clear", pin=test_pin)
            if c_restore == 200:
                msg = "sec_mode -> 0 (saved PIN kept)" if had_saved_pin else "sec_mode -> 0"
                rep.ok("Temporary PIN mode restored", msg)
            else:
                rep.fail("Temporary PIN mode restored", f"HTTP {c_restore} (reset manually in app)")


SELFTEST_MAP = (
    ("volume", "Volume `>100%` & AVRCP", "Volume >100% & AVRCP"),
    ("eq_dsp", "EQ / DSP & presets", "EQ / DSP & presets"),
    ("connect_audio", "Connect & game audio", "Connect & game audio"),
)


def check_selftest(host, port, pin, timeout_s, rep):
    code, body = post_ctrl(host, port, "/api/selftest/start", pin=pin)
    if code == 409:
        rep.skip("Interactive self-test", body.strip() or "unavailable")
        return
    if code != 200:
        rep.fail("Interactive self-test start", f"HTTP {code}: {body[:80]}")
        return

    try:
        start_data = json.loads(body)
    except json.JSONDecodeError:
        rep.fail("Interactive self-test start", "invalid JSON response")
        return

    run_id = start_data.get("id")
    print("\n[INFO] Interactive self-test started on PS4 — follow the prompts on screen (X=Works, Square=Broken, Triangle=Replay, Circle=Cancel)...")
    last_key = None
    deadline = time.monotonic() + timeout_s

    try:
        while time.monotonic() < deadline:
            time.sleep(0.5)
            sc, data, _ = get_json(host, port, "/api/selftest/status", pin=pin)
            if sc != 200 or not data:
                continue
            if run_id is not None and data.get("id") != run_id:
                continue

            state = data.get("state")
            if state == "running":
                key = (data.get("step"), data.get("label"))
                if key != last_key:
                    step_idx = int(data.get("step", 0)) + 1
                    print(f"       > Step {step_idx}/3: {data.get('label', '')}")
                    last_key = key
                continue

            results = data.get("results") or {}
            if state == "done":
                for res_key, row_label, display_name in SELFTEST_MAP:
                    rep.group(row_label)
                    val = int(results.get(res_key, 0))
                    if val == 1:
                        rep.ok(f"Self-test: {display_name}", "user marked Works")
                    elif val == 2:
                        rep.fail(f"Self-test: {display_name}", "user marked Broken")
                    else:
                        rep.skip(f"Self-test: {display_name}", "not answered")
                return
            if state == "cancelled":
                rep.group(None)
                rep.skip("Interactive self-test", "cancelled on PS4")
                return
            if state == "error":
                rep.group(None)
                rep.fail("Interactive self-test", data.get("error") or "aborted on PS4")
                return
    except KeyboardInterrupt:
        post_ctrl(host, port, "/api/selftest/answer/cancel", pin=pin)
        rep.group(None)
        rep.skip("Interactive self-test", "cancelled by Ctrl+C")
        return

    rep.group(None)
    rep.fail("Interactive self-test", f"timed out after {timeout_s}s")


def check_logs_ftp(host, ftp_port, rep):
    rep.group("Logs & `R2` update")
    try:
        with ftplib.FTP() as ftp:
            ftp.connect(host, ftp_port, timeout=8)
            ftp.login()
            for remote_path in ("/data/bta_audio/app.log", "/data/bta_audio/worker.log"):
                buf = io.BytesIO()
                try:
                    ftp.retrbinary(f"RETR {remote_path}", buf.write)
                except ftplib.error_perm as exc:
                    rep.fail(f"Fetch {remote_path}", str(exc))
                    continue

                text = buf.getvalue().decode("utf-8", errors="replace")
                lines = text.splitlines()
                scope = "total"
                if remote_path.endswith("app.log"):
                    starts = [i for i, line in enumerate(lines) if "native app starting" in line]
                    if starts:
                        lines = lines[starts[-1]:]
                        scope = "latest session"
                hits = [line.strip() for line in lines if LOG_ERROR_RE.search(line)]
                if not hits:
                    rep.ok(f"Scan {remote_path}", f"{len(lines)} line(s) ({scope}), no error markers")
                else:
                    rep.fail(f"Scan {remote_path}", f"{len(hits)} error line(s) in {len(lines)} ({scope})")
                    for sample in hits[-5:]:
                        print(f"       > {sample[:140]}")
    except OSError as exc:
        rep.fail("FTP log connection", str(exc))


def main():
    parser = argparse.ArgumentParser(description="Run automatable BTAudio4 release checks.")
    parser.add_argument("--host", required=True, help="PS4 LAN IP address")
    parser.add_argument("--port", type=int, default=8097, help="Web UI HTTP port (default: 8097)")
    parser.add_argument("--ftp-port", type=int, default=2121, help="GoldHEN FTP port (default: 2121)")
    parser.add_argument("--pin", default=None, help="Existing LAN PIN if PIN mode is already enabled")
    parser.add_argument("--forget-mac", default=None, help="Optional inactive saved profile MAC to test forgetting")
    parser.add_argument("--expect-local-only", action="store_true", help="Verify LAN is blocked (403) while Local-only is enabled on PS4")
    parser.add_argument("--skip-logs", action="store_true", help="Skip FTP log scan")
    parser.add_argument("--skip-security", action="store_true", help="Skip LAN security / PIN tests")
    parser.add_argument("--skip-selftest", action="store_true", help="Skip interactive on-PS4 self-test")
    parser.add_argument("--selftest-timeout", type=int, default=300, help="Max seconds to wait for on-PS4 self-test (default: 300)")
    parser.add_argument("--no-checklist", action="store_true", help="Do not update CHECKLIST.md")
    args = parser.parse_args()

    rep = Reporter()
    version = None
    status = None
    print(f"Running BTAudio4 release checks against {args.host}:{args.port}...\n")

    if args.expect_local_only:
        check_local_only(args.host, args.port, rep)
        if not args.no_checklist:
            version = read_local_version()
            update_checklist(CHECKLIST_PATH, version, rep.groups, preserve_fail=True)
        sys.exit(rep.summary())

    try:
        status = check_web_ui(args.host, args.port, args.pin, rep)
        if status is not None:
            version = status.get("version") or None
            check_profiles(args.host, args.port, args.pin, status, args.forget_mac, rep)
        else:
            rep.skip("Saved profiles", "status endpoint unavailable")

        if args.skip_security:
            rep.skip("LAN security", "--skip-security passed")
        else:
            check_security(args.host, args.port, args.pin, status, rep)
    except OSError as exc:
        rep.group(None)
        rep.fail("HTTP connection", str(exc))

    if args.skip_logs:
        rep.skip("Logs & `R2` update", "--skip-logs passed")
    else:
        check_logs_ftp(args.host, args.ftp_port, rep)

    if args.skip_selftest:
        rep.group(None)
        rep.skip("Interactive self-test", "--skip-selftest passed")
    elif status is not None:
        check_selftest(args.host, args.port, args.pin, args.selftest_timeout, rep)

    if not args.no_checklist:
        if not version:
            version = read_local_version()
        update_checklist(CHECKLIST_PATH, version, rep.groups)

    sys.exit(rep.summary())


if __name__ == "__main__":
    main()
