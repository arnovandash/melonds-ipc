# melonds-ipc

A local IPC control and observability interface for [melonDS](https://github.com/melonDS-emu/melonDS), for automated testing and state inspection. It ships as a patch for the Qt/SDL frontend plus a small Python client.

> **Not affiliated with melonDS.** This is an unofficial personal patch. The code was written with AI assistance. melonDS does not accept AI-generated contributions, so do not submit any of this upstream or open issues there about it.

## What it does

The patched melonDS listens on a Unix domain socket and speaks newline-delimited JSON: one request object per line, one response object per line.

| Command | Request | Response |
|---|---|---|
| ping | `{"cmd":"ping"}` | `running`, `paused`, `cycle` (frame counter) |
| screenshot | `{"cmd":"screenshot","path":"/tmp/out.png"}` | both screens stacked, 256x384 PNG |
| pause / resume | `{"cmd":"pause"}` | |
| step | `{"cmd":"step","frames":N}` | runs N frames, stays paused |
| input | `{"cmd":"input","buttons":["a"],"touch":[x,y]\|null,"clear":false}` | overrides input until `clear` |
| read_mem | `{"cmd":"read_mem","addr":0x02000000,"size":64,"cpu":"arm9"}` | `hex` (max 65536 bytes) |
| write_mem | `{"cmd":"write_mem","addr":...,"hex":"deadbeef","cpu":"arm7"}` | |
| regs | `{"cmd":"regs","cpu":"arm9"}` | `r0`..`r15`, `cpsr` |
| savestate | `{"cmd":"savestate","action":"save"\|"load","path":"..."}` | |
| reset | `{"cmd":"reset"}` | keeps the paused/running state |

Any request may carry an `id`, which is echoed in the response. Errors come back as `{"ok":false,"error":"..."}`.

## Build

Tested against melonDS commit `068ef390` on macOS (Apple Silicon) with Qt 6.12.1.

```sh
git clone https://github.com/melonDS-emu/melonDS.git
cd melonDS
git checkout 068ef390
git apply /path/to/melonds-ipc/ipc-instrumentation.patch

# macOS (Homebrew)
brew install cmake pkgconf qt sdl2 zstd libarchive faad2 enet
PKG_CONFIG_PATH=/opt/homebrew/opt/libarchive/lib/pkgconfig \
  cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$(brew --prefix qt)"
cmake --build build -j
```

The interface is behind the CMake option `ENABLE_AGENT_IPC` (default ON, Unix only). Pass `-DENABLE_AGENT_IPC=OFF` to build without it.

## Client

`ipc_ctl.py` needs only Python 3.

```sh
./ipc_ctl.py ping
./ipc_ctl.py pause
./ipc_ctl.py input --buttons a,start --touch 128,96
./ipc_ctl.py step 60
./ipc_ctl.py screenshot /tmp/out.png
./ipc_ctl.py read-mem 0x02000000 64
./ipc_ctl.py regs --cpu arm7
./ipc_ctl.py save-state /tmp/test.mln
./ipc_ctl.py input --clear
./ipc_ctl.py resume
```

Use `--socket PATH` or `SIM_IPC_SOCKET` to pick the socket, and `--json` for raw responses.

## Design

- A listener thread accepts clients and queues each request with a `std::promise`. The emulator thread drains the queue between frames, after the frontend's own messages, so all emulator state is touched on the emulator thread only.
- While paused, the emulator loop waits on a condition variable and wakes as soon as a request arrives.
- Socket: `/tmp/sim_ipc.sock`, override with `SIM_IPC_SOCKET`. Only the first emulator instance listens. A stale socket is replaced, but a live socket or a non-socket file at that path stops the server from starting.

## Caveats

- `cycle` is the emulated frame counter, not CPU cycles.
- `screenshot` needs the software renderer. The OpenGL renderers keep framebuffers on the GPU.
- ARM9 memory access also covers ITCM and DTCM. Reading I/O registers (`0x04000000` and up) can have side effects, such as popping a FIFO.
- `r15` is the pipelined PC value.

## Security

The socket is created with mode `0600`, so only your user can connect. Any process running as your user can still pause the emulator, read and write emulated memory, and make the emulator write PNGs and savestates to any path it can access, or load a savestate from one. Only load savestates you trust. Build with `-DENABLE_AGENT_IPC=OFF` when you do not need the interface.

## Layout

- `ipc-instrumentation.patch`: the full diff against melonDS. Regenerate it whenever the sources change.
- `src/frontend/qt_sdl/AgentIPC.h`, `AgentIPC.cpp`: the new sources, also contained in the patch.
- `ipc_ctl.py`: the client.

## License

GPL-3.0-or-later, the same license as melonDS. See [LICENSE](LICENSE).
