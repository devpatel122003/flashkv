"""Integration tests against the real server binary over loopback TCP.

Run: FLASHKV_BUILD=build python3 -m unittest -v tests.test_server
"""

import os
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest

BUILD = os.path.abspath(os.environ.get("FLASHKV_BUILD", "build"))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def frame(text):
    b = text.encode()
    return struct.pack("!I", len(b)) + b


def recv_exact(s, n):
    data = b""
    while len(data) < n:
        chunk = s.recv(n - len(data))
        if not chunk:
            raise ConnectionError("closed")
        data += chunk
    return data


def reply(s):
    (n,) = struct.unpack("!I", recv_exact(s, 4))
    return recv_exact(s, n).decode()


def closed(s, wait=3.0):
    """True if the peer closes the connection within `wait` seconds."""
    s.settimeout(wait)
    try:
        while True:
            if not s.recv(65536):
                return True
    except (ConnectionResetError, BrokenPipeError):
        return True
    except TimeoutError:
        return False


class Server:
    def __init__(self, *args, path=None):
        self.port = free_port()
        cmd = [os.path.join(BUILD, "server"), "--port", str(self.port), *args]
        if path:
            cmd += ["--path", path]
        self.p = subprocess.Popen(cmd, stderr=subprocess.PIPE, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            if self.p.poll() is not None:
                raise RuntimeError(self.p.stderr.read())
            try:
                socket.create_connection(("127.0.0.1", self.port), 1).close()
                return
            except OSError:
                time.sleep(0.01)
        raise RuntimeError("server did not start")

    def connect(self):
        s = socket.create_connection(("127.0.0.1", self.port), 5)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return s

    def call(self, text):
        with self.connect() as s:
            s.sendall(frame(text))
            return reply(s)

    def rss_kib(self):
        with open(f"/proc/{self.p.pid}/status") as f:
            return int(next(x for x in f if x.startswith("VmRSS")).split()[1])

    def stop(self, sig=signal.SIGTERM):
        if self.p.poll() is None:
            self.p.send_signal(sig)
            try:
                self.p.wait(10)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        self.p.stderr.close()
        return self.p.returncode


class Protocol:
    """Shared by the thread-per-connection and event-loop servers."""

    extra = ()

    def setUp(self):
        self.srv = Server("--shards", "4", "--idle-ms", "600", "--max-conns", "8", *self.extra)

    def tearDown(self):
        self.srv.stop()

    def test_pipelined_split_frames(self):
        with self.srv.connect() as s:
            data = b"".join(frame(c) for c in ["SET a 5", "GET a", "INCR a", "MGET a b a"])
            for i in range(0, len(data), 3):  # partial writes, 3 bytes at a time
                s.sendall(data[i : i + 3])
                time.sleep(0.001)
            self.assertEqual([reply(s) for _ in range(4)], ["OK", "5", "6", "6 (nil) 6"])

    def test_bad_lengths_close_the_connection(self):
        for n in (0, 65537, 0xFFFFFFFF):
            with self.srv.connect() as s:
                s.sendall(struct.pack("!I", n))
                self.assertTrue(closed(s))
        self.assertEqual(self.srv.call("SET still 1"), "OK")

    def test_premature_close_mid_frame(self):
        s = self.srv.connect()
        s.sendall(struct.pack("!I", 100) + b"SET x")
        s.close()
        self.assertEqual(self.srv.call("GET x"), "(nil)")

    def test_resp_clients_and_native_clients_share_the_store(self):
        def resp(*args):
            out = b"*%d\r\n" % len(args)
            for a in args:
                out += b"$%d\r\n%s\r\n" % (len(a), a)
            return out

        with self.srv.connect() as s:
            # Pipelined, split into 5-byte writes, plus an inline command.
            data = (
                resp(b"SET", b"r", b"7")
                + resp(b"INCR", b"r")
                + resp(b"MGET", b"r", b"none")
                + b"PING\r\n"
                + resp(b"GET", b"none")
                + resp(b"LPUSH", b"l", b"x")
            )
            for i in range(0, len(data), 5):
                s.sendall(data[i : i + 5])
                time.sleep(0.001)
            want = (
                b"+OK\r\n:8\r\n*2\r\n$1\r\n8\r\n$-1\r\n+PONG\r\n$-1\r\n"
                b"-ERR unknown command 'LPUSH'\r\n"
            )
            got = b""
            deadline = time.time() + 3
            while len(got) < len(want) and time.time() < deadline:
                got += s.recv(4096)
            self.assertEqual(got, want)
        self.assertEqual(self.srv.call("GET r"), "8")  # native client, same data
        with self.srv.connect() as s:  # malformed RESP: error reply, then closed
            s.sendall(b"*1\r\n$3\r\nGETxx")
            self.assertTrue(closed(s))

    def test_errors_are_replies(self):
        self.assertEqual(self.srv.call("BOGUS a"), "ERR syntax")
        self.assertEqual(self.srv.call("GET a b"), "ERR syntax")
        self.assertEqual(self.srv.call("SET n x"), "OK")
        self.assertEqual(self.srv.call("INCR n"), "ERR type")
        self.assertEqual(self.srv.call("SNAPSHOT"), "ERR memory")
        self.assertTrue(self.srv.call("STATS").startswith("shards=4 "))

    def test_idle_client_is_disconnected(self):
        with self.srv.connect() as s:
            t = time.time()
            self.assertTrue(closed(s, wait=5))
            self.assertLess(time.time() - t, 4)

    def test_slow_reader_is_bounded(self):
        self.srv.call("SET big " + "v" * 60000)
        base = self.srv.rss_kib()
        s = self.srv.connect()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        s.setblocking(False)
        sent = 0
        req = frame("GET big") * 64
        deadline = time.time() + 2
        dropped = False
        while time.time() < deadline and not dropped:  # never read replies
            try:
                sent += s.send(req)
            except BlockingIOError:
                time.sleep(0.01)
            except (ConnectionResetError, BrokenPipeError):
                dropped = True
            growth = self.srv.rss_kib() - base
            self.assertLess(growth, 64 * 1024, f"server grew {growth} KiB")
        self.assertGreater(sent, 0)
        s.setblocking(True)
        self.assertTrue(dropped or closed(s, wait=8))  # idle/send timeout
        s.close()
        self.assertEqual(self.srv.call("GET missing"), "(nil)")

    def test_connection_cap(self):
        time.sleep(0.3)  # let the readiness probe's connection be released
        held = [self.srv.connect() for _ in range(8)]
        for s in held:  # make sure each one was accepted
            s.sendall(frame("GET a"))
            reply(s)
        extra = self.srv.connect()
        self.assertTrue(closed(extra, wait=3))
        extra.close()
        for s in held:
            s.close()
        time.sleep(0.3)
        self.assertEqual(self.srv.call("GET a"), "(nil)")

    def test_concurrent_increments(self):
        def worker():
            with self.srv.connect() as s:
                for _ in range(300):
                    s.sendall(frame("INCR total"))
                    reply(s)

        threads = [threading.Thread(target=worker) for _ in range(6)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(self.srv.call("GET total"), "1800")


class ThreadServer(Protocol, unittest.TestCase):
    pass


class EventLoopServer(Protocol, unittest.TestCase):
    extra = ("--event-loop",)


class MultiLoopServer(Protocol, unittest.TestCase):
    extra = ("--event-loop", "--loops", "3")


class UnbatchedThreadServer(Protocol, unittest.TestCase):
    """The version 1 one-request-at-a-time path (--no-pipeline-batch)."""

    extra = ("--no-pipeline-batch",)


class Lifecycle(unittest.TestCase):
    def test_sigterm_with_connected_client(self):
        srv = Server("--idle-ms", "60000")
        s = srv.connect()
        s.sendall(frame("SET a 1"))
        reply(s)
        t = time.time()
        self.assertEqual(srv.stop(signal.SIGTERM), 0)
        self.assertLess(time.time() - t, 6)
        s.close()

    def test_sigterm_after_fd_reuse(self):
        # A client that connects and leaves frees its fd number; the next
        # accept() often gets the same number. The server must still track
        # and wake the new connection at shutdown (it used to lose it when
        # the old handler finished after the new connection was accepted).
        srv = Server("--idle-ms", "60000")
        held = []
        for _ in range(40):
            socket.create_connection(("127.0.0.1", srv.port)).close()
            s = srv.connect()
            s.sendall(frame("SET a 1"))
            self.assertEqual(reply(s), "OK")
            held.append(s)
        t = time.time()
        self.assertEqual(srv.stop(signal.SIGTERM), 0)
        self.assertLess(time.time() - t, 6)
        for s in held:
            s.close()

    def test_bad_arguments(self):
        for args in (
            ["--mode", "sync"],
            ["--mode", "nope"],
            ["--bogus"],
            ["--loops", "2"],
            ["--event-loop", "--loops", "0"],
        ):
            p = subprocess.run(
                [os.path.join(BUILD, "server"), *args],
                capture_output=True,
                text=True,
                timeout=10,
                check=False,
            )
            self.assertEqual(p.returncode, 2, args)

    def test_port_in_use_is_refused(self):
        # Several loops share a port with SO_REUSEPORT; a second server must
        # still refuse a port the first one holds instead of joining it.
        for first, second in (
            ((), ("--event-loop", "--loops", "2")),
            (("--event-loop", "--loops", "2"), ("--event-loop", "--loops", "2")),
            (("--event-loop", "--loops", "2"), ()),
        ):
            srv = Server(*first)
            try:
                p = subprocess.run(
                    [os.path.join(BUILD, "server"), "--port", str(srv.port), *second],
                    capture_output=True,
                    text=True,
                    timeout=10,
                    check=False,
                )
                self.assertEqual(p.returncode, 1, (first, second))
                self.assertIn("cannot listen", p.stderr)
                self.assertEqual(srv.call("SET a 1"), "OK")
            finally:
                srv.stop()

    def test_kill_9_keeps_acknowledged_sync_writes(self):
        with tempfile.TemporaryDirectory() as d:
            path = d + "/db"
            for mode in ("sync", "group"):
                srv = Server("--shards", "4", "--mode", mode, path=path)
                acked = 0 if mode == "sync" else int(srv.call("GET c"))
                stop = threading.Event()

                def writer(srv=srv, stop=stop):
                    nonlocal acked
                    with srv.connect() as s:
                        while not stop.is_set():
                            s.sendall(frame("INCR c"))
                            try:
                                acked = int(reply(s))
                            except (ConnectionError, OSError, ValueError):
                                return

                t = threading.Thread(target=writer)
                t.start()
                time.sleep(0.5)
                srv.p.kill()  # SIGKILL: no cleanup, no final fsync
                srv.p.wait()
                stop.set()
                t.join()
                srv.stop()
                self.assertGreater(acked, 0)
                again = Server("--shards", "4", "--mode", "sync", path=path)
                got = int(again.call("GET c"))
                again.stop()
                # Everything acknowledged survived; at most the one request
                # in flight at the kill may also have landed.
                self.assertIn(got, (acked, acked + 1), mode)

    def test_positional_arguments_still_work(self):
        with tempfile.TemporaryDirectory() as d:
            port = free_port()
            p = subprocess.Popen(
                [os.path.join(BUILD, "server"), "4", d + "/db", "--port", str(port)],
                stderr=subprocess.DEVNULL,
            )
            try:
                for _ in range(300):
                    try:
                        with socket.create_connection(("127.0.0.1", port), 1) as s:
                            s.sendall(frame("STATS"))
                            stats = reply(s)
                            break
                    except OSError:
                        time.sleep(0.01)
                self.assertIn("mode=sync", stats)
                self.assertIn("shards=4", stats)
            finally:
                p.terminate()
                p.wait(10)

    def test_snapshot_and_restart(self):
        with tempfile.TemporaryDirectory() as d:
            srv = Server("--mode", "sync", path=d + "/db")
            srv.call("SET a 1")
            self.assertEqual(srv.call("SNAPSHOT"), "OK")
            srv.call("SET b 2")
            srv.stop()
            srv = Server("--mode", "buffered", path=d + "/db")
            self.assertEqual(srv.call("MGET a b"), "1 2")
            srv.stop()


if __name__ == "__main__":
    unittest.main()
