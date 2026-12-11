#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Health checks of a running deployment, with alerts to a Telegram chat.

For a cron job every few minutes. Only the Python standard library is
used: Docker is asked over its API socket, the services on the compose
network over HTTP or TCP at their container addresses, and Telegram
through the Bot API.

Each check passes or fails with a one-line reason. A check that fails on
two runs in a row raises an alert; it is repeated every
TGL_MONITOR_REPEAT_HOURS while it lasts, and a recovery is announced.
Once a day, from TGL_MONITOR_DIGEST_HOUR on, a short digest shows that
the monitor itself runs.

Checks:
  containers  every service's container is running, healthy where it has
              a healthcheck, and did not restart since the last run. The
              services are the compose project's containers seen so far
              (kept in the state), or TGL_MONITOR_SERVICES, so a
              container that disappears is still missed. After removing
              a service on purpose, delete it from "services" in
              <state dir>/state.json.
  mysql       the server sends its handshake on the compose network
  search      OpenSearch's cluster health is green or yellow, asked from
              inside its container (Docker's exec): the engine's network
              has no address on the host
  webapi      /api/health answers "ok"
  public      TGL_MONITOR_PUBLIC_URL answers 200 through the proxy
  tdlib       the daemon's TDLib client is logged in and ready, from the
              daemon's GET /v1/status (docs/internal-api.md). The key
              is derived from WEB_APP_KEY in the daemon container's
              settings, as Docker reports them, and only sent to the
              daemon. Not ready means nothing is logged: see
              docs/tdlib-login.md.
  logging     the daemon recorded something in the last
              TGL_MONITOR_IDLE_MINUTES
  store       the janitor's last sweep found no blob missing, and no
              publish failed since the previous run
  disk        no watched file system is above TGL_MONITOR_DISK_PCT
  backup      the last backup set and its snapshot are under 26 hours old
              (when TGL_MONITOR_BACKUP_DIR is set), and the last restore
              drill passed and is under TGL_MONITOR_DRILL_DAYS old (when
              TGL_MONITOR_DRILL_LOG, the log the drill's cron job appends
              "<time> exit=<status>" to, exists)

With TGL_MONITOR_INTEGRITY_HOURS set, scripts/integrity-check.sh runs
once in that many hours (its TGL_INTEGRITY_* settings may be in
env/monitor.env too; its results go to <state dir>/integrity unless
TGL_INTEGRITY_DIR says otherwise). A counter that changed, or a run that
failed, is sent once, as a notice rather than a check.

Settings come from env/monitor.env in the checkout (mode 600, git-
ignored; see env/monitor.env.example), and the environment overrides
them. The bot token is read there and only sent to Telegram; it is never
printed or put on a command line.

Usage: scripts/monitor.py [--dry-run | --test]
  --dry-run  run the checks and print the results and what would be sent;
             no state is written and nothing is sent
  --test     send one test message (to check the bot can post to the
             chat), and nothing else
  TGL_MONITOR_SEND=print prints the messages instead of sending them, but
  keeps the state (for testing the alert rules).
"""

import base64
import datetime
import fcntl
import hashlib
import http.client
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CHECKS = ("containers", "mysql", "search", "webapi", "tdlib", "public",
          "logging", "store", "disk", "backup")
DOCKER_CHECKS = ("containers", "mysql", "search", "webapi", "tdlib",
                 "logging", "store")
INTEGRITY_SCRIPT = os.path.join(ROOT, "scripts", "integrity-check.sh")
RELOGIN_DOC = "docs/tdlib-login.md"


def load_settings():
    conf = os.environ.get("TGL_MONITOR_CONF",
                          os.path.join(ROOT, "env", "monitor.env"))
    s = {}
    try:
        with open(conf) as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                v = v.strip()
                if len(v) >= 2 and v[0] == v[-1] and v[0] in "\"'":
                    v = v[1:-1]
                s[k.strip()] = v
    except OSError:
        s["_unreadable"] = conf
    for k, v in os.environ.items():
        if k.startswith(("TGL_MONITOR_", "TGL_INTEGRITY_")) or \
                k == "DOCKER_HOST":
            s[k] = v
    return s


class Settings:
    def __init__(self, raw):
        self.raw = raw
        g = raw.get
        self.token = g("TGL_MONITOR_BOT_TOKEN", "")
        self.chat = g("TGL_MONITOR_CHAT_ID", "")
        self.public_url = g("TGL_MONITOR_PUBLIC_URL",
                            "https://tgd.gnuweeb.org/api/health")
        self.disks = g("TGL_MONITOR_DISKS", "").split()
        self.disk_pct = int(g("TGL_MONITOR_DISK_PCT", "85"))
        self.idle_min = int(g("TGL_MONITOR_IDLE_MINUTES", "30"))
        self.backup_dir = g("TGL_MONITOR_BACKUP_DIR", "")
        self.snap_dir = g("TGL_MONITOR_SNAPSHOT_DIR", "")
        self.drill_log = g("TGL_MONITOR_DRILL_LOG", os.path.expanduser(
            "~/.local/state/tgloggerd-drill/drill.log"))
        self.drill_days = float(g("TGL_MONITOR_DRILL_DAYS", "35"))
        self.repeat_h = float(g("TGL_MONITOR_REPEAT_HOURS", "6"))
        self.digest_h = int(g("TGL_MONITOR_DIGEST_HOUR", "9"))
        self.state_dir = g("TGL_MONITOR_STATE_DIR", os.path.expanduser(
            "~/.local/state/tgloggerd-monitor"))
        self.project = g("TGL_MONITOR_PROJECT", "tgloggerd")
        self.network = g("TGL_MONITOR_NETWORK", "tgloggerd_tgnet")
        self.services = g("TGL_MONITOR_SERVICES", "").split()
        self.send_mode = g("TGL_MONITOR_SEND", "")
        self.integrity_h = float(g("TGL_MONITOR_INTEGRITY_HOURS", "") or 0)
        self.docker_host = g("DOCKER_HOST", "unix:///var/run/docker.sock")
        if not self.docker_host.startswith("unix://"):
            raise SystemExit("monitor: DOCKER_HOST must be a unix socket")
        self.docker_sock = self.docker_host[len("unix://"):]


# ---------------------------------------------------------------- Docker

class UnixHTTPConnection(http.client.HTTPConnection):
    def __init__(self, path, timeout=10):
        super().__init__("localhost", timeout=timeout)
        self.path = path

    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(self.timeout)
        self.sock.connect(self.path)


class Docker:
    def __init__(self, sock):
        self.sock = sock

    def request(self, method, path, body=None, ok=(200,), timeout=10):
        c = UnixHTTPConnection(self.sock, timeout=timeout)
        try:
            if body is None:
                c.request(method, path)
            else:
                c.request(method, path, json.dumps(body),
                          {"Content-Type": "application/json"})
            r = c.getresponse()
            data = r.read()
            if r.status not in ok:
                raise RuntimeError(f"docker {path}: HTTP {r.status}")
            return data
        finally:
            c.close()

    def get(self, path):
        return self.request("GET", path)

    def json(self, path):
        return json.loads(self.get(path))

    def project_containers(self, project):
        f = json.dumps({"label": [f"com.docker.compose.project={project}"]})
        return self.json("/containers/json?all=1&filters="
                         + urllib.parse.quote(f))

    def inspect(self, cid):
        return self.json(f"/containers/{cid}/json")

    def logs_since(self, info, seconds):
        since = int(time.time() - seconds)
        raw = self.get(f"/containers/{info['Id']}/logs"
                       f"?stdout=1&stderr=1&since={since}")
        if info.get("Config", {}).get("Tty"):
            return raw.decode("utf-8", "replace")
        return b"".join(d for _, d in frames(raw)).decode("utf-8", "replace")

    def exec(self, cid, cmd, timeout=15):
        """Runs cmd in the running container cid, without a tty, and
        returns its exit code, stdout and stderr (bytes)."""
        e = json.loads(self.request(
            "POST", f"/containers/{cid}/exec",
            {"Cmd": cmd, "AttachStdout": True, "AttachStderr": True},
            ok=(201,)))["Id"]
        raw = self.request("POST", f"/exec/{e}/start",
                           {"Detach": False, "Tty": False},
                           timeout=timeout)
        out = b"".join(d for k, d in frames(raw) if k != 2)
        err = b"".join(d for k, d in frames(raw) if k == 2)
        code = self.json(f"/exec/{e}/json").get("ExitCode")
        return code, out, err


def frames(raw):
    """The (stream, data) frames of a stream Docker multiplexes when
    there is no tty: an 8-byte header per frame (stream, 3 zero bytes,
    big-endian length); stream 1 is stdout, 2 stderr."""
    i = 0
    while i + 8 <= len(raw):
        n = struct.unpack(">I", raw[i + 4:i + 8])[0]
        yield raw[i], raw[i + 8:i + 8 + n]
        i += 8 + n


def address(info, network):
    nets = info.get("NetworkSettings", {}).get("Networks", {})
    return (nets.get(network) or {}).get("IPAddress") or None


# ---------------------------------------------------------------- checks

class Run:
    def __init__(self, cfg, state, dry):
        self.cfg = cfg
        self.state = state
        self.dry = dry
        self.docker = Docker(cfg.docker_sock)
        self.result = {}
        self.by_service = {}
        self.notices = []
        self.integrity_script = INTEGRITY_SCRIPT

    def fail(self, name, reason):
        self.result[name] = reason

    def ok(self, name):
        self.result[name] = ""

    def guarded(self, name, fn):
        try:
            fn()
        except Exception as e:  # a check that breaks is a failing check
            self.fail(name, f"check failed: {e.__class__.__name__}: {e}")

    def load_containers(self):
        for c in self.docker.project_containers(self.cfg.project):
            svc = c["Labels"].get("com.docker.compose.service")
            if svc:
                self.by_service[svc] = self.docker.inspect(c["Id"])

    def container(self, svc):
        return self.by_service.get(svc)

    def check_containers(self):
        known = set(self.cfg.services or self.state.get("services", []))
        known |= set(self.by_service)
        prev = self.state.get("restarts", {})
        restarts, problems = {}, []
        for svc in sorted(known):
            info = self.by_service.get(svc)
            if not info:
                problems.append(f"{svc}: no container")
                continue
            name = info["Name"].lstrip("/")
            st = info["State"]
            health = (st.get("Health") or {}).get("Status")
            if st.get("Status") != "running":
                problems.append(f"{name}: {st.get('Status')}")
            elif health not in (None, "healthy", "starting"):
                problems.append(f"{name}: {health}")
            n = info.get("RestartCount", 0)
            restarts[info["Id"]] = n
            if n > prev.get(info["Id"], n):
                problems.append(f"{name}: restarted {n - prev[info['Id']]}x")
        self.state["services"] = sorted(known)
        self.state["restarts"] = restarts
        if problems:
            self.fail("containers", "; ".join(problems))
        else:
            self.ok("containers")

    def svc_addr(self, svc):
        info = self.container(svc)
        if not info:
            raise RuntimeError(f"no {svc} container")
        ip = address(info, self.cfg.network)
        if not ip:
            raise RuntimeError(f"{svc} is not on {self.cfg.network}")
        return ip

    def check_mysql(self):
        ip = self.svc_addr("mysql")
        with socket.create_connection((ip, 3306), timeout=5) as s:
            head = s.recv(5)
        # Handshake packet: 3-byte length, sequence id, protocol 10.
        if len(head) == 5 and head[3] == 0 and head[4] == 10:
            self.ok("mysql")
        else:
            self.fail("mysql", "no MySQL handshake")

    def http_json(self, url, timeout=10):
        with urllib.request.urlopen(url, timeout=timeout) as r:
            return json.loads(r.read())

    def check_search(self):
        if "opensearch" not in self.by_service and \
                "opensearch" not in self.state.get("services", []):
            self.ok("search")
            return
        # The engine is on a network the host has no address on
        # (docker-compose.yml, searchnet), so ask from inside: the image
        # has curl, which its healthcheck uses too.
        info = self.container("opensearch")
        if not info:
            raise RuntimeError("no opensearch container")
        code, out, err = self.docker.exec(
            info["Id"], ["curl", "-sS", "--max-time", "8",
                         "http://127.0.0.1:9200/_cluster/health"])
        if code != 0:
            msg = err.decode("utf-8", "replace").strip()[:200]
            raise RuntimeError(f"curl exited {code}: {msg}")
        status = json.loads(out)["status"]
        if status in ("green", "yellow"):
            self.ok("search")
        else:
            self.fail("search", f"cluster health {status}")

    def check_webapi(self):
        ip = self.svc_addr("webapi")
        try:
            s = self.http_json(f"http://{ip}:8081/api/health").get("status")
        except urllib.error.HTTPError as e:
            s = f"HTTP {e.code}"
        if s == "ok":
            self.ok("webapi")
        else:
            self.fail("webapi", f"/api/health: {s}")

    def check_public(self):
        try:
            # urllib's own User-Agent is refused by some proxies.
            req = urllib.request.Request(
                self.cfg.public_url,
                headers={"User-Agent": "tgloggerd-monitor/1"})
            with urllib.request.urlopen(req, timeout=20) as r:
                code = r.status
        except urllib.error.HTTPError as e:
            code = e.code
        except Exception as e:
            code = f"no answer ({e.__class__.__name__})"
        if code == 200:
            self.ok("public")
        else:
            self.fail("public", f"{self.cfg.public_url} answered {code}")

    def check_tdlib(self):
        info = self.container("tgloggerd")
        if not info:
            raise RuntimeError("no tgloggerd container")
        env = dict(e.split("=", 1) for e in info["Config"].get("Env") or []
                   if "=" in e)
        listen = env.get("TG_API_LISTEN", "")
        if not listen:
            self.fail("tdlib", "the daemon's internal API is off "
                               "(TG_API_LISTEN): TDLib state unknown")
            return
        host, _, port = listen.rpartition(":")
        host = host.strip("[]")
        if host in ("", "0.0.0.0", "::"):
            host = self.svc_addr("tgloggerd")
        bearer = api_bearer(env.get("WEB_APP_KEY", ""))
        if not bearer:
            self.fail("tdlib", "no usable WEB_APP_KEY in the daemon's "
                               "settings: TDLib state unknown")
            return
        if ":" in host:
            host = f"[{host}]"
        req = urllib.request.Request(
            f"http://{host}:{port}/v1/status",
            headers={"Authorization": "Bearer " + bearer})
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                st = json.loads(r.read())
        except urllib.error.HTTPError as e:
            self.fail("tdlib", f"the daemon's /v1/status answered HTTP "
                               f"{e.code}")
            return
        except (OSError, urllib.error.URLError) as e:
            self.fail("tdlib", f"no answer from the daemon's /v1/status "
                               f"({e.__class__.__name__})")
            return
        state = st.get("tdlib")
        if state == "ready":
            self.ok("tdlib")
            return
        since = datetime.datetime.fromtimestamp(
            st.get("since") or 0).strftime("%Y-%m-%d %H:%M")
        what = {"waiting": "not logged in, or not connected yet",
                "closing": "logged out or closed"}.get(state, "unknown state")
        self.fail("tdlib", f"TDLib client {state} since {since} ({what}): "
                           f"nothing is logged; see {RELOGIN_DOC}")

    def daemon_logs(self, seconds):
        info = self.container("tgloggerd")
        if not info:
            raise RuntimeError("no tgloggerd container")
        return self.docker.logs_since(info, seconds)

    def check_logging(self):
        text = self.daemon_logs(self.cfg.idle_min * 60)
        if re.search(r"Stored |Linked |Recorded ", text):
            self.ok("logging")
        else:
            self.fail("logging",
                      f"nothing recorded in the last {self.cfg.idle_min} min")

    def check_store(self):
        lines = [l for l in self.daemon_logs(30 * 60).splitlines()
                 if "storage: sweep done" in l]
        if not lines:
            self.ok("store")
            return
        m = re.search(r"blobs missing (\d+)", lines[-1])
        f = re.search(r"failed (\d+)\s*$", lines[-1])
        missing = int(m.group(1)) if m else 0
        failed = int(f.group(1)) if f else 0
        # "failed" counts since the daemon started: report new failures
        # only (a restart starts the count again), so one failure does
        # not stay an alert until the next restart.
        prev = self.state.get("store_failed", failed)
        new = failed - prev if failed >= prev else failed
        self.state["store_failed"] = failed
        problems = []
        if missing:
            problems.append(f"blobs missing {missing}")
        if new > 0:
            problems.append(f"{new} new failed publish(es), {failed} since "
                            f"start: see the daemon's \"Failed to store\" "
                            f"lines")
        if problems:
            self.fail("store", "last sweep: " + ", ".join(problems))
        else:
            self.ok("store")

    def check_disk(self):
        problems = []
        for fs in self.cfg.disks:
            if not os.path.ismount(fs):
                problems.append(f"{fs}: not mounted")
                continue
            u = shutil.disk_usage(fs)
            # As df: used / (used + available to users).
            pct = 100 * (u.total - u.free) // max(1, u.total - u.free
                                                  + _avail(fs))
            if pct >= self.cfg.disk_pct:
                problems.append(f"{fs}: {pct}% used")
        if problems:
            self.fail("disk", "; ".join(problems))
        else:
            self.ok("disk")

    def check_backup(self):
        if not self.cfg.backup_dir:
            return
        now, problems = time.time(), []
        m = os.path.join(self.cfg.backup_dir, "current", "MANIFEST")
        try:
            age = (now - os.stat(m).st_mtime) / 3600
            if age >= 26:
                problems.append(f"last set {age:.0f} h old")
        except OSError:
            problems.append("no backup set")
        if self.cfg.snap_dir:
            try:
                newest = max((os.stat(os.path.join(self.cfg.snap_dir, n)).st_mtime
                              for n in os.listdir(self.cfg.snap_dir)), default=0)
            except OSError:
                newest = 0
            if now - newest >= 26 * 3600:
                problems.append("no snapshot in 26 h")
        problems += self.drill_problems(now)
        if problems:
            self.fail("backup", "; ".join(problems))
        else:
            self.ok("backup")

    def drill_problems(self, now):
        """The restore drill (scripts/backup-restore-test.sh, run monthly
        by cron) appends "<ISO time> exit=<status>" to its log when it
        ends. No log means no drill is set up: nothing to check."""
        path = self.cfg.drill_log
        if not path or not os.path.exists(path):
            return []
        last = None
        try:
            with open(path, errors="replace") as f:
                for line in f:
                    m = re.match(r"(\S+) exit=(\d+)\s*$", line)
                    if m:
                        last = m
        except OSError as e:
            return [f"restore drill log unreadable: {e.strerror}"]
        if not last:
            return ["no finished restore drill in its log"]
        try:
            when = datetime.datetime.fromisoformat(last.group(1)).timestamp()
        except ValueError:
            return [f"restore drill log: bad time {last.group(1)!r}"]
        problems = []
        if last.group(2) != "0":
            problems.append(f"last restore drill failed (exit {last.group(2)},"
                            f" {last.group(1)})")
        age = (now - when) / 86400
        if age >= self.cfg.drill_days:
            problems.append(f"last restore drill {age:.0f} days old")
        return problems

    def run_integrity(self):
        """Run scripts/integrity-check.sh when it is due; what it reports
        becomes a notice, sent once."""
        if self.cfg.integrity_h <= 0:
            return
        now = time.time()
        last = self.state.get("integrity_at", 0)
        if now - last < self.cfg.integrity_h * 3600:
            return
        self.state["integrity_at"] = now
        env = dict(os.environ)
        env.update({k: v for k, v in self.cfg.raw.items()
                    if k.startswith("TGL_INTEGRITY_")})
        env.setdefault("TGL_INTEGRITY_DIR",
                       os.path.join(self.cfg.state_dir, "integrity"))
        env["DOCKER_HOST"] = self.cfg.docker_host
        # --no-save in a dry run: compare, but keep the baseline.
        args = [self.integrity_script] + (["--no-save"] if self.dry else [])
        try:
            p = subprocess.run(args, env=env, capture_output=True, text=True,
                               timeout=1800)
        except subprocess.TimeoutExpired:
            self.notices.append("integrity check did not finish in 30 min")
            return
        except OSError as e:
            self.notices.append(f"integrity check could not run: {e}")
            return
        if p.returncode == 0:
            if self.dry:
                print("integrity: no change")
            return
        if p.returncode == 1:
            lines = p.stdout.strip().splitlines()
            more = len(lines) - 20
            self.notices.append(
                "integrity check, changed since the last run:\n"
                + "\n".join(f"- {l}" for l in lines[:20])
                + (f"\n- and {more} more" if more > 0 else ""))
            return
        err = (p.stderr.strip().splitlines() or ["no message"])[-1]
        self.notices.append(f"integrity check could not run: {err}")

    def run(self):
        try:
            self.load_containers()
        except Exception as e:
            for c in DOCKER_CHECKS:
                self.fail(c, f"docker unavailable: {e}")
        else:
            for name in DOCKER_CHECKS:
                self.guarded(name, getattr(self, "check_" + name))
        for name in ("public", "disk", "backup"):
            self.guarded(name, getattr(self, "check_" + name))
        self.run_integrity()


def api_bearer(app_key):
    """The daemon's internal API key (docs/internal-api.md): BLAKE2b-256
    of a fixed label, keyed with the base64-decoded WEB_APP_KEY in any
    of the standard or URL-safe alphabets, padded or not. "" when the
    key is not usable. Never put either value in a message."""
    k = app_key.strip().replace("-", "+").replace("_", "/").rstrip("=")
    try:
        raw = base64.b64decode(k + "=" * (-len(k) % 4), validate=True)
    except ValueError:
        return ""
    if not 16 <= len(raw) <= 64:
        return ""
    return hashlib.blake2b(b"tgloggerd:internal-api:v1", key=raw,
                           digest_size=32).hexdigest()


def _avail(fs):
    st = os.statvfs(fs)
    return st.f_bavail * st.f_frsize


# ---------------------------------------------------------------- alerts

def decide(result, state, now, repeat_h, digest_h, host, notices=()):
    """Update the per-check state and return the message to send, or "".
    Notices are sent as they are, once."""
    checks = state.setdefault("checks", {})
    alerts, recovered, failing = [], [], []
    for name in sorted(result):
        reason = result[name]
        c = checks.get(name)
        if reason:
            failing.append(f"{name}: {reason}")
            if c is None:
                c = {"streak": 0, "since": now, "last": 0}
            c["streak"] += 1
            if c["streak"] >= 2 and (
                    not c["last"] or now - c["last"] >= repeat_h * 3600):
                since = datetime.datetime.fromtimestamp(c["since"])
                alerts.append(f"{name}: {reason} (since {since:%H:%M})")
                c["last"] = now
            checks[name] = c
        elif c is not None:
            if c.get("last"):
                recovered.append(name)
            del checks[name]
    parts = []
    if alerts:
        parts.append(f"tgloggerd on {host}: PROBLEM\n"
                     + "\n".join(f"- {a}" for a in alerts))
    if recovered:
        parts.append(f"tgloggerd on {host}: recovered: {', '.join(recovered)}")
    for n in notices:
        parts.append(f"tgloggerd on {host}: {n}")
    today = datetime.date.fromtimestamp(now).isoformat()
    if datetime.datetime.fromtimestamp(now).hour >= digest_h and \
            state.get("digest") != today:
        if failing:
            parts.append(f"tgloggerd on {host}: daily check, failing:\n"
                         + "\n".join(f"- {f}" for f in failing))
        else:
            parts.append(f"tgloggerd on {host}: daily check, all "
                         f"{len(result)} checks pass")
        state["digest"] = today
    return "\n".join(parts)


def send(cfg, text):
    if not cfg.token or not cfg.chat:
        raise SystemExit("monitor: TGL_MONITOR_BOT_TOKEN and "
                         "TGL_MONITOR_CHAT_ID must be set")
    data = urllib.parse.urlencode({
        "chat_id": cfg.chat, "text": text,
        "disable_web_page_preview": "true"}).encode()
    url = f"https://api.telegram.org/bot{cfg.token}/sendMessage"
    try:
        with urllib.request.urlopen(url, data=data, timeout=20) as r:
            return r.status == 200
    except Exception as e:
        # Never let the URL (it holds the token) reach the output.
        code = getattr(e, "code", e.__class__.__name__)
        print(f"monitor: sending the alert failed: {code}", file=sys.stderr)
        return False


def main():
    os.umask(0o077)  # cron's umask may be looser
    dry = "--dry-run" in sys.argv[1:]
    raw = load_settings()
    cfg = Settings(raw)
    if "_unreadable" in raw and not dry and cfg.send_mode != "print":
        raise SystemExit(f"monitor: cannot read {raw['_unreadable']}")
    if "--test" in sys.argv[1:]:
        ok = send(cfg, f"tgloggerd on {socket.gethostname()}: test message "
                       f"from the monitor; alerts will come here")
        print("sent" if ok else "not sent")
        return 0 if ok else 1
    os.makedirs(cfg.state_dir, mode=0o700, exist_ok=True)
    lock = open(os.path.join(cfg.state_dir, "lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        return 0
    state_path = os.path.join(cfg.state_dir, "state.json")
    try:
        with open(state_path) as f:
            state = json.load(f)
    except (OSError, ValueError):
        state = {}

    run = Run(cfg, state, dry)
    run.run()
    msg = decide(run.result, state, time.time(), cfg.repeat_h, cfg.digest_h,
                 socket.gethostname(), run.notices)

    if dry:
        for name in CHECKS:
            if name in run.result:
                print(f"{name:<11}{run.result[name] or 'ok'}")
        if msg:
            print("--- would send:\n" + msg)
        return 0
    if msg:
        if cfg.send_mode == "print":
            print("--- would send:\n" + msg)
        elif not send(cfg, msg):
            # Keep the old state: the next run raises the alert again.
            return 1
    tmp = state_path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(state, f)
    os.replace(tmp, state_path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
