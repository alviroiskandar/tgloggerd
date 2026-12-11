#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests of scripts/monitor.py's rules that need no Docker: the TDLib
login check against a stand-in for the daemon's GET /v1/status on
loopback, the search check against a stand-in for Docker's exec API on
a Unix socket, the integrity hook with a stand-in for
scripts/integrity-check.sh, and the alerts they lead to. Nothing is sent
and no settings file is read.

Usage: scripts/test-monitor.py [-v]
"""

import base64
import datetime
import hashlib
import http.server
import importlib.util
import json
import os
import socketserver
import struct
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True  # no __pycache__ in the checkout
spec = importlib.util.spec_from_file_location(
    "monitor", os.path.join(HERE, "monitor.py"))
monitor = importlib.util.module_from_spec(spec)
spec.loader.exec_module(monitor)

APP_KEY = base64.b64encode(bytes(range(32))).decode()
BEARER = hashlib.blake2b(b"tgloggerd:internal-api:v1",
                         key=bytes(range(32)), digest_size=32).hexdigest()


class FakeDaemon(http.server.BaseHTTPRequestHandler):
    status = {"tdlib": "ready", "since": 1763400000}

    def do_GET(self):
        if self.headers.get("Authorization") != "Bearer " + BEARER:
            self.send_response(401)
            self.end_headers()
            return
        body = json.dumps(self.status).encode()
        self.send_response(200 if self.path == "/v1/status" else 404)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def settings(**extra):
    raw = {"TGL_MONITOR_STATE_DIR": tempfile.mkdtemp(),
           "DOCKER_HOST": "unix:///nonexistent"}
    raw.update(extra)
    return monitor.Settings(raw)


def daemon_info(env, ip="127.0.0.1"):
    return {"Config": {"Env": env},
            "NetworkSettings": {"Networks": {"tgloggerd_tgnet":
                                             {"IPAddress": ip}}}}


class TdlibCheck(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                  FakeDaemon)
        cls.port = cls.srv.server_address[1]
        cls.thread = threading.Thread(target=cls.srv.serve_forever,
                                      daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.srv.shutdown()
        cls.srv.server_close()

    def run_check(self, env, status=None):
        FakeDaemon.status = status or {"tdlib": "ready", "since": 1}
        run = monitor.Run(settings(), {}, False)
        run.by_service["tgloggerd"] = daemon_info(env)
        run.guarded("tdlib", run.check_tdlib)
        return run.result["tdlib"]

    def env(self, key=APP_KEY, listen=None):
        return ["PATH=/usr/bin", f"WEB_APP_KEY={key}",
                f"TG_API_LISTEN={listen or f'0.0.0.0:{self.port}'}"]

    def test_ready_passes(self):
        self.assertEqual(self.run_check(self.env()), "")

    def test_waiting_fails(self):
        r = self.run_check(self.env(), {"tdlib": "waiting",
                                        "since": int(time.time())})
        self.assertIn("waiting", r)
        self.assertIn("docs/tdlib-login.md", r)

    def test_closing_fails(self):
        r = self.run_check(self.env(), {"tdlib": "closing", "since": 0})
        self.assertIn("closing", r)

    def test_url_safe_unpadded_key(self):
        k = base64.urlsafe_b64encode(bytes(range(32))).decode().rstrip("=")
        self.assertEqual(self.run_check(self.env(key=k)), "")

    def test_wrong_key_fails_without_showing_it(self):
        other = base64.b64encode(b"x" * 32).decode()
        r = self.run_check(self.env(key=other))
        self.assertIn("401", r)
        self.assertNotIn(other, r)
        self.assertNotIn(BEARER, r)

    def test_short_key_fails_without_showing_it(self):
        k = base64.b64encode(b"short").decode()
        r = self.run_check(self.env(key=k))
        self.assertIn("WEB_APP_KEY", r)
        self.assertNotIn(k, r)

    def test_api_off_fails(self):
        r = self.run_check(["WEB_APP_KEY=" + APP_KEY, "TG_API_LISTEN="])
        self.assertIn("TG_API_LISTEN", r)

    def test_no_answer_fails(self):
        s = __import__("socket").socket()
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
        s.close()  # nothing listens there now
        r = self.run_check(self.env(listen=f"0.0.0.0:{port}"))
        self.assertIn("no answer", r)

    def test_no_container_fails(self):
        run = monitor.Run(settings(), {}, False)
        run.guarded("tdlib", run.check_tdlib)
        self.assertTrue(run.result["tdlib"])

    def test_alert_after_two_runs(self):
        state = {}
        for i, want in ((0, False), (1, True)):
            msg = monitor.decide({"tdlib": "TDLib client waiting"}, state,
                                 1000.0 + i * 300, 6, 25, "h")
            self.assertEqual("tdlib: TDLib client waiting" in msg, want)


class FakeDockerAPI(http.server.BaseHTTPRequestHandler):
    """Docker's exec endpoints, as the search check uses them: create,
    start without a tty (a multiplexed stream, read until the daemon
    closes it), inspect for the exit code."""
    stdout, stderr, code = b"", b"", 0
    cmds = []

    def reply(self, status, body, ctype="application/json"):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        req = json.loads(self.rfile.read(n) or b"{}")
        if self.path == "/containers/os1/exec":
            FakeDockerAPI.cmds.append(req["Cmd"])
            self.reply(201, b'{"Id": "e1"}')
        elif self.path == "/exec/e1/start" and req.get("Detach") is False:
            body = b""
            for k, d in ((1, self.stdout), (2, self.stderr)):
                if d:
                    body += bytes([k, 0, 0, 0]) + struct.pack(">I", len(d)) + d
            self.reply(200, body, "application/vnd.docker.multiplexed-stream")
        else:
            self.reply(404, b'{"message": "no such container"}')

    def do_GET(self):
        if self.path == "/exec/e1/json":
            self.reply(200, json.dumps({"ExitCode": self.code}).encode())
        else:
            self.reply(404, b"{}")

    def address_string(self):
        return "docker"

    def log_message(self, *args):
        pass


class UnixHTTPServer(socketserver.ThreadingMixIn,
                     socketserver.UnixStreamServer):
    daemon_threads = True

    def get_request(self):
        req, _ = super().get_request()
        return req, ("docker", 0)


class SearchCheck(unittest.TestCase):
    """The engine's network has no address on the host, so the check
    asks from inside its container, through Docker's exec API."""

    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.mkdtemp()
        cls.sock = os.path.join(cls.dir, "docker.sock")
        cls.srv = UnixHTTPServer(cls.sock, FakeDockerAPI)
        cls.thread = threading.Thread(target=cls.srv.serve_forever,
                                      daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.srv.shutdown()
        cls.srv.server_close()
        os.unlink(cls.sock)
        os.rmdir(cls.dir)

    def run_check(self, stdout=b"", stderr=b"", code=0, container=True):
        FakeDockerAPI.stdout, FakeDockerAPI.stderr = stdout, stderr
        FakeDockerAPI.code = code
        FakeDockerAPI.cmds = []
        run = monitor.Run(settings(DOCKER_HOST="unix://" + self.sock),
                          {}, False)
        if container:
            run.by_service["opensearch"] = {"Id": "os1"}
        run.guarded("search", run.check_search)
        return run.result["search"]

    def test_yellow_passes_asked_inside_the_container(self):
        r = self.run_check(b'{"cluster_name": "c", "status": "yellow"}')
        self.assertEqual(r, "")
        self.assertEqual(len(FakeDockerAPI.cmds), 1)
        cmd = FakeDockerAPI.cmds[0]
        self.assertEqual(cmd[0], "curl")
        self.assertIn("http://127.0.0.1:9200/_cluster/health", cmd)

    def test_green_passes(self):
        self.assertEqual(self.run_check(b'{"status": "green"}'), "")

    def test_red_fails(self):
        r = self.run_check(b'{"status": "red"}')
        self.assertEqual(r, "cluster health red")

    def test_no_answer_fails_with_curls_reason(self):
        r = self.run_check(stderr=b"curl: (7) Failed to connect\n", code=7)
        self.assertIn("curl exited 7", r)
        self.assertIn("Failed to connect", r)

    def test_stopped_container_fails(self):
        run = monitor.Run(settings(DOCKER_HOST="unix://" + self.sock),
                          {}, False)
        run.by_service["opensearch"] = {"Id": "gone"}
        run.guarded("search", run.check_search)
        self.assertIn("HTTP 404", run.result["search"])

    def test_not_deployed_passes(self):
        self.assertEqual(self.run_check(container=False), "")

    def test_missing_container_of_a_known_service_fails(self):
        run = monitor.Run(settings(DOCKER_HOST="unix://" + self.sock),
                          {"services": ["opensearch"]}, False)
        run.guarded("search", run.check_search)
        self.assertIn("no opensearch container", run.result["search"])


class DrillCheck(unittest.TestCase):
    """The restore drill's log, as its cron job writes it."""

    def problems(self, lines, now=None, **raw):
        d = tempfile.mkdtemp()
        log = os.path.join(d, "drill.log")
        if lines is not None:
            with open(log, "w") as f:
                f.write("".join(l + "\n" for l in lines))
        raw.setdefault("TGL_MONITOR_DRILL_LOG", log)
        run = monitor.Run(settings(**raw), {}, True)
        return run.drill_problems(now or time.time())

    def at(self, days_ago):
        t = time.time() - days_ago * 86400
        return datetime.datetime.fromtimestamp(t).astimezone().isoformat(
            timespec="seconds")

    def test_no_log_is_not_checked(self):
        self.assertEqual(self.problems(None), [])

    def test_recent_pass(self):
        self.assertEqual(self.problems(
            ["noise from the drill", f"{self.at(3)} exit=0"]), [])

    def test_failed_drill(self):
        p = self.problems([f"{self.at(40)} exit=0", f"{self.at(2)} exit=1"])
        self.assertEqual(len(p), 1)
        self.assertIn("failed (exit 1", p[0])

    def test_old_drill(self):
        p = self.problems([f"{self.at(36)} exit=0"])
        self.assertEqual(p, ["last restore drill 36 days old"])

    def test_old_limit_setting(self):
        self.assertEqual(self.problems([f"{self.at(36)} exit=0"],
                                       TGL_MONITOR_DRILL_DAYS="40"), [])

    def test_log_without_a_finished_drill(self):
        self.assertEqual(self.problems(["starting mysql"]),
                         ["no finished restore drill in its log"])

    def test_off_when_setting_empty(self):
        self.assertEqual(self.problems(["garbage"], TGL_MONITOR_DRILL_LOG=""),
                         [])


class IntegrityHook(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.script = os.path.join(self.dir, "fake-integrity.sh")
        self.log = os.path.join(self.dir, "calls")

    def fake(self, rc, out="", err=""):
        with open(self.script, "w") as f:
            f.write("#!/bin/sh\n"
                    'echo "$* dir=$TGL_INTEGRITY_DIR'
                    f' db=$TGL_INTEGRITY_DB_CNF" >>"{self.log}"\n'
                    f"printf '%s' '{out}'\n"
                    f"printf '%s' '{err}' >&2\n"
                    f"exit {rc}\n")
        os.chmod(self.script, 0o700)

    def calls(self):
        try:
            with open(self.log) as f:
                return f.read().splitlines()
        except OSError:
            return []

    def hook(self, state, dry=False, **raw):
        raw.setdefault("TGL_MONITOR_INTEGRITY_HOURS", "168")
        cfg = settings(**raw)
        run = monitor.Run(cfg, state, dry)
        run.integrity_script = self.script
        run.run_integrity()
        return run

    def test_off_unless_configured(self):
        self.fake(1, "x: 0 -> 1\n")
        run = self.hook({}, TGL_MONITOR_INTEGRITY_HOURS="")
        self.assertEqual(self.calls(), [])
        self.assertEqual(run.notices, [])

    def test_change_is_a_notice_once(self):
        self.fake(1, "msg_count_off.users: 3 -> 4\n")
        state = {}
        run = self.hook(state, TGL_INTEGRITY_DB_CNF="/x/db.cnf")
        self.assertEqual(len(run.notices), 1)
        self.assertIn("msg_count_off.users: 3 -> 4", run.notices[0])
        self.assertEqual(len(self.calls()), 1)
        self.assertIn("db=/x/db.cnf", self.calls()[0])
        self.assertIn("dir=" + os.path.join(run.cfg.state_dir, "integrity"),
                      self.calls()[0])
        msg = monitor.decide({}, state, time.time(), 6, 25, "h",
                             run.notices)
        self.assertIn("msg_count_off.users: 3 -> 4", msg)
        # Not due again until the interval has passed.
        run = self.hook(state)
        self.assertEqual(len(self.calls()), 1)
        self.assertEqual(run.notices, [])
        state["integrity_at"] -= 169 * 3600
        self.fake(0)
        run = self.hook(state)
        self.assertEqual(len(self.calls()), 2)
        self.assertEqual(run.notices, [])

    def test_failure_is_a_notice(self):
        self.fake(2, "", "integrity-check: the checks failed (exit 1): "
                         "ERROR 3024 (HY000): timeout\n")
        run = self.hook({})
        self.assertEqual(len(run.notices), 1)
        self.assertIn("could not run", run.notices[0])
        self.assertIn("ERROR 3024", run.notices[0])

    def test_dry_run_keeps_the_baseline(self):
        self.fake(0)
        self.hook({}, dry=True)
        self.assertTrue(self.calls()[0].startswith("--no-save"))


if __name__ == "__main__":
    unittest.main()
