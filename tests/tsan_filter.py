#!/usr/bin/env python3
"""Print ThreadSanitizer reports that are about memory.

TSan assumes that all threads share one descriptor table. MyTerminal gives each
tab thread its own (unshare(CLONE_FILES)), so "races" on descriptor numbers are
expected and are dropped here: both accesses are then made by a system-call
interceptor. Everything else is printed and makes the exit status 1.
"""
import glob
import re
import sys

SYSCALLS = {"open", "openat", "open64", "close", "read", "write", "writev", "readv", "poll", "dup", "dup2", "pipe",
            "pipe2", "fcntl", "fcntl64", "recvmsg", "sendmsg", "socket", "connect", "epoll_wait", "epoll_ctl",
            "epoll_create1", "opendir", "readdir", "closedir", "fopen", "fclose", "memfd_create", "fdopen", "recv",
            "send", "select", "ppoll", "eventfd", "fstat", "fstat64", "ioctl", "mmap"}
bad = dropped = 0
for name in glob.glob(sys.argv[1] + "*"):
    for report in open(name, errors="replace").read().split("==================")[1::2]:
        tops = re.findall(r"^\s+#0 (\S+)", report, re.M)[:2]
        if "file descriptor" in report or (len(tops) == 2 and all(t in SYSCALLS for t in tops)):
            dropped += 1
        else:
            bad += 1
            print(report[:3500])
print(f"ThreadSanitizer: {bad} memory reports, {dropped} descriptor-table reports ignored")
sys.exit(bad != 0)
