# MyTerminal

A terminal emulator **and** a Unix shell in C, built directly on Xlib and POSIX system calls.
No VTE, no readline, no `/bin/bash` behind the prompt: the window, the VT/xterm emulation, the
line editor, the shell language and the job control are all in this repository.

![Scripts, pipes, multi-line input, job control and completion](docs/img/shell.png)

| Full-screen programs work | `multiWatch` runs commands side by side |
|---|---|
| ![vim in a tab](docs/img/vim.png) | ![multiWatch](docs/img/multiwatch.png) |

## Highlights

- **Real terminal.** Every job runs on its own pseudo-terminal, so `vim`, `top`, `less`, `nano`,
  `python3` or a nested `bash` behave as in any other terminal: 24-bit colour, mouse, alternate screen, resizing, Unicode.
- **Two execution modes, one behaviour.** A tab is a POSIX thread (default) or a forked process
  (`useProcess=True`). The same test suite passes in both.
- **Its own shell.** Recursive-descent parser and tree-walking executor for pipelines, redirections, here-documents,
  quoting, nested `$(...)`, arithmetic, globbing, `if`/`for`/`while`/`case`, functions, `trap` and scripts.
- **Job control** with process groups and signals: `Ctrl+C`, `Ctrl+Z`, `&`, `jobs`, `fg`, `bg`, `kill %1`.
- **Shared history** of 10,000 commands in shared memory, guarded by a process-shared semaphore that survives a tab being
  killed while holding it. Searching uses a suffix automaton.
- **Rebindable keys**, tabs, X11 clipboard, 10,000 lines of scrollback that re-wrap when the window is resized.
- **No busy waiting.** With nothing to do, the program sleeps in `poll()` without a timeout.

## Build and run

Linux with an X server (WSLg works). GCC or Clang, GNU Make, and:

```sh
sudo apt install build-essential pkg-config libx11-dev libxft-dev fonts-dejavu-core   # Debian, Ubuntu
sudo dnf install gcc make pkgconf libX11-devel libXft-devel dejavu-sans-mono-fonts    # Fedora
sudo pacman -S base-devel libx11 libxft ttf-dejavu                                    # Arch

make
./myterminal                    # tabs are threads
./myterminal useProcess=True    # tabs are processes
./myterminal script.sh args     # run a script without a window
```

`make install` copies the program to `/usr/local/bin` (change it with `PREFIX=`).

## Using it

| Key | Action | Key | Action |
|---|---|---|---|
| `Ctrl+Shift+T` / `Ctrl+Shift+W` | open / close a tab | `Ctrl+A` / `Ctrl+E` | start / end of line |
| `Alt+1` … `Alt+9` | go to a tab | `Ctrl+←` / `Ctrl+→` | word left / right |
| `Ctrl+PgUp` / `Ctrl+PgDn` | previous / next tab | `Ctrl+U` / `Ctrl+K` | delete to start / end |
| `Ctrl+Shift+C` / `Ctrl+Shift+V` | copy / paste | `Ctrl+W` / `Ctrl+Y` | delete word / put it back |
| `Shift+PgUp` / `Shift+PgDn` | scroll | `↑` / `↓` | history |
| `Ctrl+C` / `Ctrl+Z` / `Ctrl+\` | interrupt / suspend / quit | `Ctrl+R` | search the history |
| `Ctrl++` / `Ctrl+-` / `Ctrl+0` | font size | `Tab` | complete a file name |
| `Ctrl+L` | clear the screen | `Ctrl+D` | end of file / close the tab |

Selecting with the mouse copies to the primary selection (middle click pastes); double and triple clicks take a word
and a line. Holding `Shift` selects even when a program uses the mouse itself. Pasting several lines puts them in the
editor as one command, and nothing runs before you press Enter.

**Completion.** One match is inserted. Several are extended to their common prefix and listed with numbers; type a
number to pick one.

**History search.** `Ctrl+R` asks for a term, then prints the latest command equal to it, or otherwise all commands
that share the longest common substring (more than two characters) with it.

**multiWatch.** `multiWatch ["date +%T", "ls | wc -l"]` runs the commands in parallel, prints each piece of output
with the command and a timestamp, and repeats each command 2 s after it finished (`-n SECONDS` changes that).
`Ctrl+C` stops all of them.

### Configuration

Settings live in `~/.myterminalrc`; [examples/myterminalrc](examples/myterminalrc) documents all of them.

```sh
hotkeys                          # list the actions and their keys
hotkeys set line-start ctrl+g    # change one now, and for the next start
reload                           # apply an edited ~/.myterminalrc
```

An invalid or conflicting binding is reported and falls back to its default. Commands in `~/.myterminal_profile` run
when a tab opens, which is the place for aliases and exports. The history is in `~/.myterminal_history`.

### The shell language

Supported: pipelines, `&&` `||` `;` `&` `!`, subshells and groups, `<` `>` `>>` `<>` `>&` `&>` `<<` `<<-` `<<<`,
single, double and `$'...'` quotes, `$(...)` and backticks, `$((...))` and `((...))`, `${x:-…}` and the other operators
for defaults, trimming, replacing, slicing and case, globs, `{a,b}` and `{1..9}`, `if`, `for` (both kinds),
`while`, `until`, `case`, `[[ ]]`, functions with `local`, `set -euxo pipefail`, `trap`, `time`, aliases.

Script files (`./s.sh`, `bash s.sh`, `source s.sh`) are interpreted by MyTerminal itself. A script with a syntax
error is reported and not started. Installed programs found in `$PATH` that happen to be shell scripts, and `bash` or
`sh -c` typed as commands, still use the real shell.

**Not supported:** arrays, `<(...)`, `getopts`, `select`, `declare`, `ulimit`, `shopt`, extended globs. They are
reported as errors instead of being misread. A few variables that only bash sets (`$LINENO`, `$FUNCNAME`) stay empty.

## Tests

```sh
make test       # unit tests, comparison with bash, GUI tests in both modes (needs xvfb)
make asan       # the same under AddressSanitizer and UndefinedBehaviorSanitizer
make tsan       # GUI tests in thread mode under ThreadSanitizer
make fuzz       # libFuzzer on the emulator, parser, arithmetic, completion, protocol (needs clang)
make oracle     # replay recorded vim/less/top/... sessions in tmux and here, compare screens
```

| Suite | What it does | Checks |
|---|---|---|
| `tests/unit.c` | emulator, re-wrapping, parser, history (8 concurrent writers and one killed inside the lock), configuration, editor | 939 |
| `tests/bash_compat` | runs each case in bash and in MyTerminal; output and exit status must be equal | 243 cases |
| `tests/gui_test.c` | drives the real window with X11 key and mouse events and reads the screen back | 358 in thread mode, 364 in process mode |

`docs/DESIGN.md` explains how it works and why.

## Known limits

- At most 64 tabs. In thread mode a crash inside MyTerminal would take all tabs with it; that is what process mode is for.
- Thread mode needs `unshare()`, which some containers block. MyTerminal then says so and uses process mode.
- Letters that need complex shaping (Devanagari, Arabic) are drawn one by one, and emoji without colour.
- `set quoted_newline keep` makes `"a\<newline>b"` print two lines, as in the example of the original assignment. The
  default joins them, as bash does.

## Background

Started as the term project of Computing Lab (CS69201) and then rewritten. The assignment asked for a tabbed X11 shell
with thread and process modes, multi-line input, redirection, pipes, `multiWatch`, hotkeys, job control, searchable
history, completion and a script interpreter.
