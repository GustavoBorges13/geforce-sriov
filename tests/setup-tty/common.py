# SPDX-License-Identifier: MIT
"""A scripted terminal session with tests/test_setup_tty_host: a real pty, answers sent as a person types them.

Every wait has one bound (EXPECT_SECONDS); a wait that runs out is a failure that shows the text seen so far. Nothing is
retried and nothing sleeps: the harness reads the terminal until the text it waits for arrives or the bound passes.
"""
import os
import shlex
import subprocess
import pty
import select
import shutil
import signal
import sys
import tempfile
import time

EXPECT_SECONDS = 10


class Failure(Exception):
    pass


class Session:
    def __init__(self, host, fixture, args=()):
        self.root = tempfile.mkdtemp(prefix="gs-tty-%s." % fixture, dir=os.environ.get("TMPDIR", "/tmp"))
        self.text = ""
        self.pos = 0
        self.status = None
        pid, fd = pty.fork()
        if pid == 0:
            os.environ["GS_TEST_ALLOW_ROOT"] = os.environ.get("GS_TEST_ALLOW_ROOT", "")
            os.execv(host, [host, "--fixture", fixture, "--root", self.root] + list(args))
        self.pid, self.fd = pid, fd
        self.fixture = fixture
        self.host = host

    def _read(self, deadline):
        left = deadline - time.monotonic()
        if left <= 0:
            return False
        r, _, _ = select.select([self.fd], [], [], left)
        if not r:
            return False
        try:
            data = os.read(self.fd, 65536)
        except OSError:
            return False
        if not data:
            return False
        self.text += data.decode("utf-8", "replace").replace("\r\n", "\n")
        return True

    def expect(self, needle, seconds=EXPECT_SECONDS):
        """Wait until needle is in the text after the last match; move past it."""
        deadline = time.monotonic() + seconds
        while True:
            at = self.text.find(needle, self.pos)
            if at >= 0:
                self.pos = at + len(needle)
                return
            if not self._read(deadline):
                raise Failure("[%s] timed out waiting for %r; the terminal showed:\n%s" % (self.fixture, needle, self.text[self.pos:]))

    def send(self, line):
        """Type line and Enter ('' is Enter alone)."""
        os.write(self.fd, (line + "\r").encode())

    def send_eof(self):
        os.write(self.fd, b"\x04")

    def finish(self):
        """Read to the end of the session; the exit status.

        The terminal reports end-of-file as soon as the child has closed its last descriptor, which happens inside exit()
        before the child can be reaped; a status check at that instant fails on a busy machine although the session is over.
        So the end of the text only starts the wait for the exit, bounded by the same deadline, on a pidfd (no polling).
        """
        deadline = time.monotonic() + EXPECT_SECONDS
        while self._read(deadline):
            pass
        exited = False
        left = deadline - time.monotonic()
        if left > 0:
            pidfd = os.pidfd_open(self.pid)
            try:
                exited = bool(select.select([pidfd], [], [], left)[0])
            finally:
                os.close(pidfd)
        if not exited:
            os.kill(self.pid, signal.SIGKILL)
            os.waitpid(self.pid, 0)
            raise Failure("[%s] the session did not end within %d s; the terminal showed:\n%s" % (self.fixture, EXPECT_SECONDS, self.text[self.pos:]))
        _, st = os.waitpid(self.pid, 0)
        self.status = os.waitstatus_to_exitcode(st)
        self.check_repeat()
        return self.status

    def check_repeat(self):
        """Every command setup printed to repeat the run is one setup takes: its words go through setup's own parser
        (test_setup_tty_host --parse-setup), and a run with GPUs names each of them with --device."""
        marker = "To repeat this setup without questions, run:\n  sudo "
        for line in (chunk.split("\n")[0] for chunk in self.text.split(marker)[1:]):
            words = shlex.split(line.strip())
            check(len(words) > 2 and words[1] == "setup", "[%s] the repeat command is not a setup command: %r" % (self.fixture, line))
            done = subprocess.run([self.host, "--parse-setup"] + words[2:], capture_output=True, text=True)
            check(done.returncode == 0, "[%s] setup does not take its own repeat command %r: %s" % (self.fixture, line, done.stderr))
            check("--device" in words, "[%s] the repeat command names no GPU: %r" % (self.fixture, line))

    def log(self):
        path = os.path.join(self.root, "setup.log")
        return open(path).read() if os.path.exists(path) else ""

    def since_start_until(self, marker):
        at = self.text.find(marker)
        return self.text if at < 0 else self.text[:at]

    def cleanup(self):
        try:
            os.kill(self.pid, signal.SIGKILL)
        except OSError:
            pass
        shutil.rmtree(self.root, ignore_errors=True)


class Pipe:
    """One run of tests/test_setup_tty_host with no terminal: standard input from /dev/null, the output to a pipe."""

    def __init__(self, host, fixture, args=()):
        self.root = tempfile.mkdtemp(prefix="gs-pipe-%s." % fixture, dir=os.environ.get("TMPDIR", "/tmp"))
        self.fixture = fixture
        env = dict(os.environ, GS_TEST_ALLOW_ROOT=os.environ.get("GS_TEST_ALLOW_ROOT", ""))
        run = subprocess.run([host, "--fixture", fixture, "--root", self.root] + list(args), stdin=subprocess.DEVNULL,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, timeout=EXPECT_SECONDS)
        self.status = run.returncode
        self.text = run.stdout.decode(errors="replace")

    def log(self):
        path = os.path.join(self.root, "setup.log")
        return open(path).read() if os.path.exists(path) else ""

    def read(self, name):
        path = os.path.join(self.root, name)
        return open(path).read() if os.path.exists(path) else None

    def cleanup(self):
        shutil.rmtree(self.root, ignore_errors=True)


def check(cond, what, session=None):
    if not cond:
        raise Failure(what + ("\n" + session.text if session else ""))
