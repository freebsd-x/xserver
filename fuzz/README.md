# Fuzzing

libFuzzer harnesses with ASan + UBSan (review #6). They build only in a
separate folder:

    meson setup build-fuzz -Dfuzz=true --buildtype debugoptimized
    ninja -C build-fuzz xbus_fuzz

## xbus_fuzz: the XBus dispatcher

Each input becomes one message from an untrusted app, handed to
`XBusDispatcher::ProcessMessage` (input layout: top of `xbus_fuzz.cc`).

    mkdir -p /tmp/xf/home && cd /tmp/xf
    HOME=/tmp/xf/home ~/freebsd-x/build-fuzz/xbus_fuzz \
        -dict=$HOME/freebsd-x/core/xserver/fuzz/xbus.dict \
        -max_len=300 -timeout=10 -print_funcs=0 -max_total_time=1800

Run it in a scratch folder with a scratch `HOME`: before the first input the
harness writes `xbus-fuzz-last-input` there, then enters Capsicum capability
mode, so nothing the services do can reach outside the process (no programs,
no files by path, no sockets).

What that means:

- **Crash files.** libFuzzer can't write them in the sandbox. After a crash,
  `xbus-fuzz-last-input` holds the input that caused it.
- **Stacks.** The sanitizers can't symbolize in the sandbox either (the report
  may stop at a `sanitizer_procmaps_bsd.cpp` CHECK). Replay the input outside it:

      HOME=/tmp/xf/home FBX_FUZZ_NO_SANDBOX=1 FBX_FUZZ_LAST=/tmp/xf/r \
          ~/freebsd-x/build-fuzz/xbus_fuzz xbus-fuzz-last-input

  Outside the sandbox the services really act (run programs, write files):
  replay single inputs only, never fuzz that way. If it doesn't fail outside,
  the failure depends on a call the sandbox refused: replay it inside under
  `ktrace -t cnps` to see the refused call before the abort.
- **Every file and program call fails.** That is how an error path is reached
  that is rare on a real desktop (a permission error, a full disk). The
  compositor must survive those too, so such a crash is a real bug.
- `-print_funcs=0`: printing new functions symbolizes them, which deadlocks
  in the sandbox.

For long runs, `run-xbus-fuzz.sh DIR SECONDS` does this for you: on each
finding it stops the fuzzer, keeps the input as `DIR/finding-N` with its
stack in `finding-N.txt`, and fuzzes on.

`xbus.dict` lists the services apps may call (`xbus_policy::kAppServices`);
regenerate it when that list changes.

## Regressions

`regressions/xbus/` holds inputs that once crashed it, each named for its bug.
`meson test -C build-fuzz --suite fuzz` replays them.

| Input | Bug |
| --- | --- |
| `config-exists-throws` | A throwing `std::filesystem::exists` in ConfigService terminated the compositor when the call failed (`fs_noexcept.h`) |
| `config-key-unterminated` | ConfigService read a key with no zero byte past the end of the message (heap overflow) |
| `appmanager-search-unterminated` | AppManager's search read a 128-byte query with no zero byte past its struct (stack overflow); 20 such reads fixed with `wire_string.h` |

## Other harnesses

- `xjs_fuzz` (same build folder): xweb's JavaScript engine, parser, VM and
  JIT; see the top of `sdk/xweb/fuzz/xjs_fuzz.cc`. Not sandboxed (a script
  can reach nothing outside the engine), so crash files are written as usual.
- xdrm's ioctls: `kernel/xdrm/tests/fuzz/README.md` (built by its own script).
