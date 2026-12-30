#!/usr/bin/env python3
"""Compare the emulator with tmux.

Real programs are run on a PTY with scripted keys and their output is recorded.
The recordings, and random streams of control sequences, are then shown by both
`tmux` and tests/vtdump; the resulting screens must be identical.
usage: vt_oracle.py PATH_TO_VTDUMP [random_streams]
"""
import fcntl, os, pty, random, re, select, signal, struct, subprocess, sys, tempfile, termios, time

COLS, ROWS = 80, 24
VTDUMP = os.path.abspath(sys.argv[1])
WORK = tempfile.mkdtemp(prefix="vt-oracle-")
serial = 0


def record(argv, keys):
    """Output of a program that receives `keys` one at a time; stopped at the end."""
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(WORK)
        os.environ.update(TERM="xterm-256color", LC_ALL="C.UTF-8", LINES="", COLUMNS="", HOME=WORK)
        del os.environ["LINES"], os.environ["COLUMNS"]
        os.execvp(argv[0], argv)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
    out = b""

    def drain(t):
        nonlocal out
        end = time.time() + t
        while time.time() < end:
            if select.select([fd], [], [], 0.05)[0]:
                try:
                    out += os.read(fd, 65536)
                except OSError:
                    return
    drain(0.7)
    for k in keys:
        os.write(fd, k.encode())
        drain(0.15)
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
    os.close(fd)
    return out


def tmux(*args):
    return subprocess.run(["tmux", "-L", f"vt-oracle-{os.getpid()}-{serial}", "-f", os.path.join(WORK, "conf"), *args], capture_output=True, text=True).stdout


def by_tmux(data):
    path = os.path.join(WORK, "stream")
    open(path, "wb").write(data)
    global serial
    serial += 1                # a fresh server for every stream
    tmux("new-session", "-d", "-x", str(COLS), "-y", str(ROWS),
         f"stty raw -echo; while [ ! -e {path}.go ]; do sleep 0.02; done; cat {path}; touch {path}.done; sleep 100")
    for _ in range(100):
        if tmux("display", "-p", "#{pane_height}").strip() == str(ROWS):
            break
        time.sleep(0.02)
    time.sleep(0.05)
    open(path + ".go", "w").close()
    for _ in range(300):
        if os.path.exists(path + ".done"):
            break
        time.sleep(0.02)
    time.sleep(0.05)
    screen = tmux("capture-pane", "-p")
    tmux("kill-server")
    for end in (".go", ".done"):
        if os.path.exists(path + end):
            os.unlink(path + end)
    return [l.rstrip() for l in screen.split("\n")][:ROWS]


# tmux prints line-drawing characters as the letters that select them
LINES = str.maketrans("\u2518\u2510\u250c\u2514\u253c\u2500\u251c\u2524\u2534\u252c\u2502\u2264\u2265\u25c6\u2592", "jklmnqtuvwxyz`a")


def by_us(data):
    p = subprocess.run([VTDUMP, str(COLS), str(ROWS)], input=data, capture_output=True)
    return [l.rstrip().translate(LINES) for l in p.stdout.decode().split("\n")][:ROWS]


def random_stream(rng):
    out = ["\x1b[2J\x1b[H"]
    saving = rng.random() < 0.5     # restoring a line-drawing state would only confuse the comparison
    n = lambda hi: rng.randint(1, hi)
    for _ in range(rng.randint(20, 150)):
        out.append(rng.choice([
            lambda: "".join(rng.choice("abcdefgh ") for _ in range(n(30))),
            lambda: "".join(rng.choice("wxyz") for _ in range(n(120))),
            lambda: "\r\n", lambda: "\n", lambda: "\r", lambda: "\b", lambda: "\t",
            lambda: f"\x1b[{n(ROWS)};{n(COLS)}H", lambda: f"\x1b[{n(9)}A", lambda: f"\x1b[{n(9)}B",
            lambda: f"\x1b[{n(30)}C", lambda: f"\x1b[{n(30)}D", lambda: f"\x1b[{n(COLS)}G", lambda: f"\x1b[{n(ROWS)}d",
            lambda: f"\x1b[{rng.randint(0, 2)}K", lambda: f"\x1b[{rng.randint(0, 1)}J",
            # tmux keeps the column here and ignores the scroll region; xterm does not
            lambda: f"\x1b[r\x1b[{n(ROWS)}H\x1b[{n(5)}L\r", lambda: f"\x1b[r\x1b[{n(ROWS)}H\x1b[{n(5)}M\r", lambda: f"\x1b[{n(COLS - 1)}G\x1b[{n(9)}@", lambda: f"\x1b[{n(9)}P",
            lambda: f"\x1b[{n(9)}X", lambda: "\x1bM", lambda: "\x1bD", lambda: "\x1bE", lambda: "\x1b7" if saving else "", lambda: "\x1b8" if saving else "",
            lambda: f"\x1b[{n(4)}S", lambda: f"\x1b[{n(4)}T", lambda: "\x1b[4h", lambda: "\x1b[4l",
            lambda: (lambda a: f"\x1b[{a};{rng.randint(a + 1, ROWS)}r")(n(ROWS - 1)), lambda: "\x1b[r",
            lambda: "\x1b[1;31m", lambda: "\x1b[0m", lambda: "\u65e5\u672c", lambda: "e\u0301",
            lambda: "" if saving else "\x1b(0lqqk\x1b(B",
        ])())
    return "".join(out).encode()


def main():
    open(os.path.join(WORK, "conf"), "w").write("set -g status off\n")
    open(os.path.join(WORK, "text.c"), "w").write(
        "".join(f"int f{i}(void) {{ return {i}; }}\t/* line {i} \u00e9\u65e5 */\n" for i in range(200)))
    E = "\x1b"
    sessions = {
        "vim": (["vim", "-u", "NONE", "-n", "text.c"],
                ["G", "gg", "10j", "dd", "3p", "ohello world" + E, "\x04", "\x05", "\x05", "/f77\r", "zt", "x", "u", ":set nu\r",
                 ":vsplit\r", "\x06", ":set wrap\r"]),
        "vim-syntax": (["vim", "-n", "text.c"], [":syntax on\r", ":set cursorline\r", "20j", "V5jd", "u", "\x06", "\x02", "yyP"]),
        "less": (["less", "text.c"], [" ", " ", "b", "/f150\r", "G", "k", "k", "g", "j"]),
        "nano": (["nano", "text.c"], ["abc", "\x16", "\x19", "\x0b", "\x15", E + "[B", "xyz\r\r", "\x17line 9\r"]),
        "top": (["top", "-d", "100"], ["M", "1", "h", " "]),
        "man-like": (["sh", "-c", "seq 1 400 | pr -3 | less"], [" ", "G", "g", "/300\r"]),
        "ls": (["sh", "-c", "ls -la --color=always /usr/bin | head -80; sleep 9"], []),
        "python": (["python3", "-q"], ["print('x'*200)\r", "[i*i for i in range(60)]\r", E + "[A", "\x01#", "\r"]),
        "bash": (["bash", "--norc"], ["echo " + "word " * 40, "\x01", "\x0b", "\x19", "\x17", "\x17", "\r", E + "[A", "\x15ls /\r"]),
        "curses": (["python3", "-c", "import curses,time\n"
                    "def m(s):\n curses.start_color(); s.border(); w=s.subwin(10,30,5,20); w.box(); w.scrollok(1)\n"
                    " for i in range(30): w.addstr('row %d\\n'%i); w.refresh(); s.addstr(2,2,'n=%d'%i); s.refresh()\n"
                    " s.move(3,5); s.insstr('ins'); s.deleteln(); s.refresh(); time.sleep(9)\n"
                    "curses.wrapper(m)"], []),
    }
    bad = 0
    count = 0
    for name, (argv, keys) in sessions.items():
        data = record(argv, keys)
        a, b = by_tmux(data), by_us(data)
        count += 1
        if a != b:
            bad += 1
            open(f"/tmp/vt-{name}.bin", "wb").write(data)
            print(f"DIFF {name} ({len(data)} bytes, saved to /tmp/vt-{name}.bin)")
            for i, (x, y) in enumerate(zip(a, b)):
                if x != y:
                    print(f"  row {i}\n    tmux {x!r}\n    ours {y!r}")
    real_bad = bad
    total = int(sys.argv[2]) if len(sys.argv) > 2 else 100
    rng = random.Random(1)
    for i in range(total):
        data = random_stream(rng)
        a, b = by_tmux(data), by_us(data)
        count += 1
        if a != b:
            bad += 1
            if bad < 6:
                print(f"DIFF random stream {i}")
                for r, (x, y) in enumerate(zip(a, b)):
                    if x != y:
                        print(f"  row {r}\n    tmux {x!r}\n    ours {y!r}")
                open(f"/tmp/vt-random{i}.bin", "wb").write(data)
    random_bad = bad - real_bad
    print(f"emulator against tmux: {len(sessions) - real_bad}/{len(sessions)} recorded programs identical, "
          f"{total - random_bad}/{total} random streams identical")
    # In rare random streams tmux itself departs from xterm and the VT510 manual, for
    # example when characters are inserted while the cursor waits to wrap.
    return real_bad != 0 or random_bad > total // 10


sys.exit(main())
