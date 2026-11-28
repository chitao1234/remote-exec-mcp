c89 OS/2 test bundle
====================

This directory is self-contained. Do not build anything on OS/2.

Run from this directory in an OS/2 command prompt:

    run-tests.cmd

The batch file runs the prebuilt unit tests and the reverse-protocol peer.
It prints a PASSED/FAILED summary and returns to the command prompt; it does
not call EXIT, so the output stays visible. For non-interactive runs use
`cmd /c run-tests.cmd`.

Files:

    remote-exec-daemon-c89.exe  C89 daemon under test
    c89-test-core.exe           core/buffer/block/config tests
    c89-test-wire.exe           wire/TLV/envelope tests
    c89-test-yamux.exe          yamux state-machine tests
    c89-peer.exe                generic reverse broker peer (exec/stdin/stop/release)
    run-tests.cmd               only run entry point
    manifest.txt                bundle contents

The peer starts the daemon on loopback through the OS/2 port layer, performs
the reverse registration and yamux handshake, and exercises exec output, exit
status, config/request workdir and shell selection, stdin polling, stop,
release, and request timeouts. No Rust, cargo, make, or compiler is needed.
