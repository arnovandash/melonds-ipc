# melonds-ipc: notes for agents

An unofficial patch for melonDS plus a Python client. Read `README.md` for the protocol, design and caveats.

## Rules

- melonDS does not allow AI contributions, and its `AGENTS.md` forbids agents from modifying its files. Never edit a melonDS checkout, never open issues or pull requests upstream, and never push to melonDS remotes.
- Work only in this repo. To test, unpack a clean melonDS copy elsewhere (for example `git -C <melonDS> archive <commit> | tar -x -C <tmp>`), apply the patch there and build there.
- After changing `src/frontend/qt_sdl/AgentIPC.*`, regenerate `ipc-instrumentation.patch`: put unmodified and modified copies of the touched melonDS files in `a/` and `b/` trees with repo-relative paths, run `diff -ruN a b`, then check the result with `git -C <melonDS> apply --check`.
- Keep the GPL-3.0-or-later headers on new source files.
- The patch targets melonDS commit `068ef390`. If you rebase it onto a newer commit, update the README.

## Build notes (macOS)

`libarchive` from Homebrew is keg-only: configure with `PKG_CONFIG_PATH=/opt/homebrew/opt/libarchive/lib/pkgconfig` and `-DCMAKE_PREFIX_PATH="$(brew --prefix qt)"`.
