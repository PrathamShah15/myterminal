# Design of MyTerminal

1. [Overview](#1-overview)
2. [Thread mode and process mode](#2-thread-mode-and-process-mode)
3. [The GUI and its event loop](#3-the-gui-and-its-event-loop)
4. [Terminal emulation](#4-terminal-emulation)
5. [From a line to processes](#5-from-a-line-to-processes)
6. [Jobs, sessions and signals](#6-jobs-sessions-and-signals)
7. [Pipes and redirection](#7-pipes-and-redirection)
8. [Shared history](#8-shared-history)
9. [multiWatch](#9-multiwatch)
10. [Line editor, completion, key bindings](#10-line-editor-completion-key-bindings)
11. [Testing](#11-testing)
12. [Trade-offs](#12-trade-offs)

## 1. Overview

```text
  GUI process, main thread                         one per tab: a thread or a process
 +----------------------------------+             +-----------------------------------------+
 | gui.c     events, tabs, clipboard|  M_LINE     | tab.c    main loop, prompt              |
 | render.c  fonts, colours, drawing|  M_INPUT    | parse.c  text -> syntax tree            |
 | vt.c      emulator, one per tab  |  M_SIGNAL   | expand.c words, globs, $(...)           |
 | edit.c    line editor, completion| ==========> | exec.c   runs the tree, redirections    |
 | config.c  ~/.myterminalrc        |  two pipes  | builtin.c, test.c, printf.c, arith.c    |
 |                                  | <========== | multiwatch.c                            |
 |                                  |  M_OUTPUT   | job.c    PTYs, sessions, signals        |
 +----------------+-----------------+  M_PROMPT   +--------+--------------------------------+
                  |                                        | fork, one leader per job
                  |      history.c: shared memory          v
                  +------- + semaphore -------+     leader --fork x N--> cmd1 | cmd2 | ...
```

The GUI is the only part that uses X11. A tab is a complete shell that never sees the window: it reads messages from one
pipe and writes messages to another. The messages (`proto.h`) are a type byte, a length and a payload, and they are the
same in both modes.

| File | Role |
|---|---|
| `util.c` | buffers, arenas, UTF-8, descriptor helpers |
| `parse.c`, `ast.h` | recursive-descent parser; the tree lives in one arena |
| `expand.c`, `arith.c` | braces, tilde, parameters, substitution, splitting, globbing; 64-bit arithmetic |
| `exec.c` | executor, redirections, functions, traps, deciding who interprets a script |
| `job.c`, `tab.c`, `tab.h` | jobs and PTYs; the tab's event pump and main loop |
| `history.c` | shared ring, history file, search |
| `vt.c`, `render.c`, `gui.c` | emulator, drawing, window |
| `edit.c`, `config.c` | editing and completion; settings and key bindings |

## 2. Thread mode and process mode

A thread shares everything with its process, but a shell tab needs private things: a working directory (`cd`), a umask,
and a descriptor table (`exec 2>file`, or `dup2()` around a redirected builtin). The usual answers are a global lock
around `chdir()`, or simulating the directory by rewriting paths. Both are slow or wrong somewhere.

MyTerminal calls `unshare(CLONE_FS | CLONE_FILES)` at the start of each tab thread. On Linux this gives exactly those
three things to one thread, without privileges, while memory stays shared. From then on the same code runs in both
modes:

| | Thread mode | Process mode |
|---|---|---|
| Start | `pthread_create`, then `unshare` | `fork` |
| Memory | shared | separate |
| Directory, umask, descriptors | private through `unshare` | private anyway |
| Talks to the GUI through | two pipes | two pipes |
| History | `MAP_SHARED` memory + semaphore | the same mapping, inherited |
| Crash of one tab | ends the program | the tab shows the signal, the others go on |

`spawn_thread()` waits on a semaphore until the new thread has unshared its table. Only then may the GUI close its copies
of the tab's pipe ends.

Commands typed by the user are child processes in both modes.

**Forking from a threaded program.** A child created by `fork()` contains only the calling thread, and a lock held by
another thread stays locked in the child forever. The child therefore uses nothing that such a lock could guard: glibc
makes `malloc` safe across `fork()`, and the history lock is in shared memory, where its owner still exists to release it.

## 3. The GUI and its event loop

One `poll()` waits for the X connection, the pipe of every tab, tabs whose output pipe was full, and a pipe that signal
handlers write to. The timeout is infinite unless a frame is due, so an idle window uses no CPU (the tests check this).

- X events come first, so keys stay responsive while a command floods the screen.
- At most 256 KB is taken from one tab per round, and frames are at least 12 ms apart. `yes` cannot starve the keyboard.
- Writes to a tab never block. What does not fit into the pipe waits in a buffer. A tab may block writing output, but the
  GUI always reads, so the two cannot deadlock.
- Frames are drawn on a pixmap and copied to the window in one request. Only changed rows are drawn again.
- A tab process that does not end within half a second after its pipes were closed is killed, so closing never freezes
  the window.

**Clipboard.** Both `PRIMARY` and `CLIPBOARD` are served. Incoming data may use the incremental `INCR` protocol. Control
characters are removed from pasted text, so a paste cannot carry escape sequences.

## 4. Terminal emulation

`vt.c` turns bytes into a grid of cells. It is a state machine for the VT100/xterm sequences: cursor movement, erasing,
inserting, scroll regions, the alternate screen, SGR with 256 colours and RGB, line-drawing characters, mouse and paste
modes, status reports. Wide characters take two cells and the code never leaves half of one behind.

Lines are addressed by absolute numbers that do not change when text scrolls. The view, the selection and the position of
the command line are stored this way.

**Re-wrapping.** Rows that continue on the next row are marked. On a resize, marked rows are joined into logical lines
and laid out again at the new width; the cursor and the first visible row move along as (line, offset) pairs.

## 5. From a line to processes

**Parsing.** The parser goes straight from characters to a tree. A `$(` makes it call itself until the matching `)`, so
nesting, comments and `case` patterns inside a substitution need no special scanning. When the text ends inside any
construct, the result is *incomplete*, and that is all the `>` prompt needs. Depth is limited, so hostile input cannot
overflow the stack.

**Memory.** Each tree is in one arena and is freed at once. A function keeps a reference to the arena it was defined in.

**Expansion** builds the text next to a mask that says which characters were quoted. Splitting and globbing look at the
mask, and quote removal needs no separate step.

**Where things run.** Builtins, functions and control flow run in the tab itself. External commands, pipelines, subshells
and background commands are jobs. A single external command is expanded in the tab before the fork, so `${x:=v}` and
`$((i++))` keep their effect.

**Scripts.** After the fork, a text file that has no `#!` line, or one naming `sh` or `bash`, is parsed completely and
executed by the same interpreter. Nothing runs if it has a syntax error. Files in `$PATH` directories are left to the
kernel, because system scripts may need features this shell does not have.

## 6. Jobs, sessions and signals

`Ctrl+Z`, `/dev/tty`, password prompts and full-screen programs all depend on a *controlling terminal*, and that belongs
to a session. A thread cannot have a session of its own, so in thread mode one PTY per tab would not work: its programs
would find the terminal that MyTerminal was started from, or none.

So the unit is the job, not the tab:

```text
tab ──fork──> leader:  setsid(), opens the PTY (it becomes the controlling terminal)
                 └──fork x N──> pipeline in its own process group, in the foreground of that PTY
```

- The **leader** waits with `sigwait()` and reports *started*, *stopped*, *continued* and *done* through a pipe that the
  tab polls. Since the leader is in another process group of the same session, the pipeline is not orphaned and
  `SIGTSTP` works.
- `fg` and `bg` are `SIGUSR1` and `SIGUSR2` to the leader. It gives the terminal to the job (`tcsetpgrp`) or takes it
  back, then sends `SIGCONT`. Doing both in one place avoids the race in which the job reads before it owns the terminal.
- A background job that reads the terminal is stopped by `SIGTTIN`, as in other shells.
- Each job keeps its own terminal modes: a suspended `vim` finds its raw mode again.
- When a tab disappears, even by `SIGKILL`, its PTY masters close and the kernel hangs up every job.

**Ctrl+C** arrives as an X event. The GUI sends `M_SIGNAL`, and the tab calls `kill()` on the foreground process group of
the job's PTY. If the program has switched signal keys off (raw mode), it receives the character instead. If a builtin
or a loop is running, a flag stops the executor; loops check for messages at least every 5 ms.

**Order of output.** Only the tab writes to the GUI, and it empties the job's PTY before it sends the next prompt, so
output cannot appear after the prompt that follows it.

**Typing ahead.** Keys a program did not read are taken back from its PTY when it ends and are given to the next command
or to the line editor. A key can still be on its way to the tab when the prompt appears, while the next key already
finds the editor. To keep them in order, the tab reports how many typed bytes it has received, and the GUI holds newer
keys until everything it sent has come back.

Tabs keep all signals blocked and children reset them. In the GUI, handlers only write a byte to a pipe.

## 7. Pipes and redirection

A pipeline of N commands uses N−1 pipes and N children. The leader keeps no pipe ends, otherwise a reader would never
see end of file. Files are opened in the child, so two background jobs reading the same file have separate offsets, and
a missing input file is reported instead of running the command.

For a redirected builtin, the tab saves the descriptor with `F_DUPFD_CLOEXEC` (to 10 or above), uses `dup2()` and
restores it afterwards. Here-documents are written to a `memfd`, which cannot deadlock on size as a pipe could.

A tab never waits deaf. Opening or using a FIFO goes through non-blocking calls and the tab's event pump, so `Ctrl+C` and
closing the tab still work.

## 8. Shared history

One anonymous shared mapping is created before the first tab. It holds a ring of 10,000 entries and a circular text area.
Entries have increasing sequence numbers, so a tab that is browsing keeps its place while others add commands.

**Locking.** A process-shared semaphore protects it. Semaphores have no owner, so a tab killed inside the critical
section would block everyone. The holder therefore stores its thread id. A waiter that times out checks whether that
thread is dead, or a zombie, and takes the lock over with a compare-and-swap. Updates are ordered so that the ring is
valid after an interruption at any point. The unit tests kill a process holding the lock while eight others write.

**File.** Commands are appended under `flock()`, so several windows can share the file. It is cut to the last 10,000
commands by writing a new file and renaming it.

**Search.** Finding the longest common substring with a table costs O(n·m) per command. Instead, a suffix automaton of
the search term is built once and each command is scanned in O(n). A test compares it with the obvious algorithm on
random data.

## 9. multiWatch

Each command gets a process group and a pipe. One `poll()` covers all pipes, the GUI and the time of the next re-run.
Output that arrives within 40 ms is shown as one block, and a line without its newline is shown after 250 ms. On
`Ctrl+C` every group gets `SIGTERM`, then `SIGKILL` after 300 ms, and is reaped.

The argument list is split with the quoting mask from section 5, so `["a, b", "c | d"]` is two commands.

## 10. Line editor, completion, key bindings

The editor lives in the GUI because it needs keys such as `Ctrl+Shift+C` that have no byte representation. It draws by
feeding prompt and text to a scratch emulator of the same width and copying the rows. Wrapping, wide characters and
colours in the prompt then follow the same rules as program output. If background output arrives, the line is removed,
the output continues where it stopped, and the line is drawn below it.

Completion finds the word at the cursor with a small quote-aware scanner, lists the directory, sorts, and computes the
common prefix. Results are quoted to match what was typed.

Key bindings are checked once the whole file is read, so swapping two keys is legal. A conflicting custom binding returns
to its default. That may cause another conflict, so the check repeats; it ends because each round removes one custom
binding.

## 11. Testing

| Method | Finds |
|---|---|
| Unit tests | logic errors in isolated modules, including random re-wrapping and search |
| bash as reference | differences in the shell language |
| tmux as reference | differences in the emulator, using recordings of real programs |
| GUI tests in both modes | everything between a key press and the screen: races, leaks, leftover processes, idle CPU |
| ASan, UBSan, LSan | memory errors, undefined behaviour, leaks |
| TSan | data races between tabs and the GUI |
| libFuzzer | hangs and crashes on arbitrary input |

ThreadSanitizer assumes that threads share descriptors. Since tabs do not, it reports "races" on descriptor numbers;
`tests/tsan_filter.py` drops those and nothing else.

AddressSanitizer has a limit too: its allocator does not protect its locks across `fork()` in a threaded program, as
glibc's does. Under heavy load a child can therefore hang inside ASan in thread mode. The normal build was run for about
90,000 process launches from three tab threads, while the GUI thread allocated memory all the time, without a hang.

Fuzzing found a real bug: an unterminated backquote inside double quotes sent the parser into an endless loop.

The tests read the screen through a hook: with `MYTERMINAL_DUMP=file` set, `SIGUSR1` writes the text of all tabs.

## 12. Trade-offs

- **PTYs instead of plain pipes for output.** The assignment suggested pipes. Programs check whether they talk to a
  terminal, so pipes would exclude `vim`, `less`, colours and line-buffered output. Pipes are still used between GUI and
  tabs, in pipelines, for `$(...)` and for multiWatch.
- **One extra process per job.** The leader costs one more `fork()`. In return both modes share one implementation.
- **A new shell instead of embedding bash.** More work and fewer features, but it was the point of the project.
- **Thread mode cannot isolate crashes.** That is inherent in threads and the reason process mode exists.
- **`"a\<newline>b"`.** The assignment's example shows two output lines, while its text asks for bash's rules, which
  join them. The default follows bash; `set quoted_newline keep` gives the example's output.
