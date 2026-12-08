"""Member A independent server tests. Run in WSL from the repository root:
    make
    python3 docs/test_member_a.py

This uses only Python's standard library and a real server subprocess. It is a
mock-client test, not a claim of client/server integration testing.
"""
import hashlib
import os
import pathlib
import socket
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
SERVER = ROOT / "server"
passed = 0


def recv_exact(conn, n):
    data = bytearray()
    while len(data) < n:
        part = conn.recv(min(113, n - len(data)))
        if not part:
            raise EOFError("unexpected EOF")
        data.extend(part)
    return bytes(data)


def recv_line(conn):
    data = bytearray()
    while True:
        c = recv_exact(conn, 1)
        if c == b"\n":
            return data.decode()
        data.extend(c)


def send_frag(conn, data, size):
    for start in range(0, len(data), size):
        conn.sendall(data[start:start + size])


def send_cmd(conn, cmd, frag=1):
    send_frag(conn, (cmd + "\n").encode(), frag)


def connect():
    for _ in range(50):
        try:
            s = socket.create_connection(("127.0.0.1", 9000), timeout=1)
            s.settimeout(5)
            return s
        except OSError:
            time.sleep(0.1)
    raise RuntimeError("server did not start")


def call(conn, cmd, expected, frag=1):
    send_cmd(conn, cmd, frag)
    got = recv_line(conn)
    assert got == expected, (cmd, got, expected)


def call_err(conn, cmd, frag=1):
    send_cmd(conn, cmd, frag)
    got = recv_line(conn)
    assert got.startswith("ERR "), (cmd, got)
    return got


def ls(conn):
    send_cmd(conn, "LS")
    line = recv_line(conn)
    assert line.startswith("OK "), line
    n = int(line[3:])
    return recv_exact(conn, n)


def get(conn, path):
    send_cmd(conn, "GET " + path)
    line = recv_line(conn)
    assert line.startswith("OK "), line
    n = int(line[3:])
    return line, recv_exact(conn, n)


def put(conn, path, payload, frag=7):
    send_cmd(conn, f"PUT {path} {len(payload)}")
    assert recv_line(conn) == "READY", "PUT not READY"
    send_frag(conn, payload, frag)
    assert recv_line(conn) == "OK", "PUT not OK"


def expect_closed(conn):
    try:
        got = conn.recv(1)
    except (ConnectionResetError, socket.timeout):
        return
    assert got == b"", got


def scenario(root):
    global passed
    s = connect()
    call(s, "PING", "OK PONG", frag=1)
    call(s, "PWD", "OK /")
    assert ls(s) == b"", "root should be empty (symlink is skipped)"
    call(s, "MKDIR demo", "OK")
    call(s, "CD demo", "OK")
    call(s, "PWD", "OK /demo")
    call(s, "TOUCH a.txt", "OK")
    listing = ls(s)
    assert b"F a.txt\n" in listing, listing
    call(s, "RM a.txt", "OK")
    call(s, "CD ..", "OK")
    call(s, "RMDIR demo", "OK")
    passed += 1
    print("PASS ordinary directory/file commands")

    data = b"hello, socket\n"
    put(s, "keep.txt", data)
    call(s, "TOUCH keep.txt", "OK")  # must not truncate
    _, got = get(s, "keep.txt")
    assert got == data, (got, data)
    call_err(s, "PUT keep.txt 5")  # overwrite is rejected; no payload follows
    call(s, "PING", "OK PONG")
    passed += 1
    print("PASS TOUCH no-truncate, PUT overwrite rejection")

    binary = bytes(range(256)) * 2048
    put(s, "bin.dat", binary, frag=7)
    _, got = get(s, "bin.dat")
    assert hashlib.sha256(got).digest() == hashlib.sha256(binary).digest()
    put(s, "empty.dat", b"")
    _, got = get(s, "empty.dat")
    assert got == b""
    passed += 1
    print("PASS binary and empty file round-trip")

    call(s, "MKDIR d", "OK")
    put(s, "d/f", b"abc")
    call_err(s, "RMDIR d")
    got = call_err(s, "RM d")
    assert "not a regular file" in got
    call(s, "RM d/f", "OK")
    call(s, "RMDIR d", "OK")
    call_err(s, "GET missing")
    call_err(s, "GET /etc/passwd")
    call_err(s, "GET link")
    call_err(s, "CD link")
    call_err(s, "PUT link/x 1")
    call_err(s, "CD ../..")
    call_err(s, "BOGUS")
    passed += 1
    print("PASS error responses and path/symlink rejection")

    # Fragmented command line and fragmented LS payload read.
    call(s, "PING", "OK PONG", frag=1)
    listing = ls(s)
    assert b"F bin.dat\n" in listing and b"F empty.dat\n" in listing
    assert b"F bin.dat\n" in listing and b"F empty.dat\n" in listing
    passed += 1
    print("PASS fragmented command and LS payload")

    send_cmd(s, "QUIT")
    assert recv_line(s) == "OK"
    expect_closed(s)
    s.close()
    passed += 1
    print("PASS QUIT closes connection")

    # Reconnect after a normal session.
    s = connect()
    call(s, "PING", "OK PONG")
    call(s, "QUIT", "OK")
    s.close()
    passed += 1
    print("PASS reconnect after QUIT")

    # Interrupted PUT: incomplete file is removed and server accepts again.
    s = connect()
    send_cmd(s, "PUT partial.bin 100")
    assert recv_line(s) == "READY"
    send_frag(s, b"0123456789", 3)
    s.close()
    time.sleep(0.3)
    assert not (root / "partial.bin").exists(), "partial upload was not removed"
    s = connect()
    call(s, "PING", "OK PONG")
    call(s, "QUIT", "OK")
    s.close()
    passed += 1
    print("PASS interrupted PUT cleanup and reconnect")

    # Interrupted GET: server must not die; next connection works.
    s = connect()
    send_cmd(s, "GET bin.dat")
    line = recv_line(s)
    assert line.startswith("OK ")
    s.close()
    time.sleep(0.3)
    s = connect()
    call(s, "PING", "OK PONG")
    call(s, "QUIT", "OK")
    s.close()
    passed += 1
    print("PASS interrupted GET and reconnect")

    # Illegal PUT length closes the session; server remains usable.
    s = connect()
    send_cmd(s, "PUT bad 18446744073709551616")
    expect_closed(s)
    s.close()
    s = connect()
    call(s, "PING", "OK PONG")
    call(s, "QUIT", "OK")
    s.close()
    passed += 1
    print("PASS illegal length closes session")


def main():
    with tempfile.TemporaryDirectory(prefix="member_a_") as tmp:
        base = pathlib.Path(tmp)
        root = base / "server_files"
        root.mkdir()
        try:
            os.symlink("/tmp", root / "link")
        except OSError as exc:
            raise RuntimeError("cannot create symlink for test: " + str(exc))
        server = subprocess.Popen([str(SERVER)], cwd=base,
                                  stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL)
        try:
            scenario(root)
        finally:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
        print(f"{passed} independent Mock-Client cases passed")


if __name__ == "__main__":
    main()



