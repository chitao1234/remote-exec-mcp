c89 OS/2 test bundle
====================

This directory is self-contained. Do not build anything on OS/2.

Run from this directory in an OS/2 command prompt:

    run-tests.exe

The runner reads tests.txt and starts each prebuilt test through the OS/2 port
layer. It prints one line per test with the duration and exit status, and a
summary at the end. The exit code is 0 when every test passes and 1 when any
test fails. For non-interactive runs use `cmd /c run-tests.exe`.

Test output is captured in %TMP%\run-tests-logs; when a test fails its log
tail is printed. `run-tests.exe --list` prints the test names, and
`run-tests.exe peer` runs only the named entry.

Files:

    remote-exec-daemon-c89.exe  C89 daemon under test
    run-tests.exe               test runner
    tests.txt                   test list (name command)
    c89-test-core.exe           core/buffer/block/config tests
    c89-test-wire.exe           wire/TLV/envelope tests
    c89-test-yamux.exe          yamux state-machine tests
    c89-peer.exe                generic reverse broker peer (exec/stdin/stop/release)
    c89-test-doserror.exe       DosError popup-disable test driver
    c89-doserror-probe.exe      fault probe used by the DosError test
    manifest.txt                bundle contents

The peer starts the daemon on loopback through the OS/2 port layer, performs
the reverse registration and yamux handshake, and exercises exec output, exit
status, config/request workdir and shell selection, stdin polling, stop,
release, request timeouts, large output, concurrent sessions, spawn failures,
session limits, and peer-close shutdown. It also checks the UTF-8 round trip,
invalid UTF-8 rejection, raw-byte output conversion, the child locale, and
slash-normalized workdirs. No Rust, cargo, make, or compiler is needed.
