# Ladybird

[Ladybird](https://ladybird.org) is a truly independent web browser, using a novel engine based on web standards.

## About this fork

The `zweipunkt` branch adds zweipunkt, a server that renders pages for other programs. It is the server for
[ladybird.el](https://github.com/dakra/ladybird.el), an Emacs package that shows Ladybird pages in a buffer, and for
the tool with which agents drive pages.

`zweipunkt` opens no window. It renders pages, sends the changed pixels and page events to its client, and takes
keyboard, mouse and commands back, over standard input and output or a Unix socket. With a socket, pages outlive the
client that shows them, and the server can run on another machine, reached over ssh. `ladybird --headless=server` is
the same server. The protocol is described in
[plans/01-protocol.md](https://github.com/dakra/ladybird.el/blob/main/plans/01-protocol.md) of ladybird.el.

A [release](https://github.com/dakra/zweipunkt/releases) has an archive for macOS 14.4 or later on arm64 and one for
Linux on x86_64 with glibc 2.39 or later, as in Ubuntu 24.04. Unpack it anywhere and start `bin/zweipunkt` in it.

- Linux needs the package `ca-certificates` for https pages, and the library `libpipewire-0.3.so.0` for the camera.
- macOS refuses to start programs from an archive that a browser fetched, as they are not notarized.
  `xattr -dr com.apple.quarantine DIRECTORY` lifts that. An archive fetched with `curl` is not affected.

To build it instead:

```bash
git clone --branch zweipunkt https://github.com/dakra/zweipunkt
cd zweipunkt
./Meta/ladybird.py build
```

The program is `Build/release/bin/zweipunkt` on Linux and `Build/release/bin/Ladybird.app/Contents/MacOS/zweipunkt` on
macOS. It can be started through a symbolic link.

See the [build instructions](Documentation/BuildInstructionsLadybird.md) for the dependencies, and the
[README of ladybird.el](https://github.com/dakra/ladybird.el#readme) for using it from Emacs.
[UI/Zweipunkt/RELEASING.md](UI/Zweipunkt/RELEASING.md) tells how a release is made.

This fork is not affiliated with the Ladybird project. The branch is rebased onto upstream from time to time. Please
report problems with zweipunkt [to ladybird.el](https://github.com/dakra/ladybird.el/issues), not upstream.

The rest of this README is upstream's.

> [!IMPORTANT]
> Ladybird is alpha software, so some websites won’t work, and it will crash sometimes.
> When that happens, tell us! You can report a broken site from inside the browser.
> After a crash, you can read the crash report and decide whether to send it.
> Our [privacy policy](https://ladybird.org/privacy/) has the details.

## Features

We aim to build a complete, usable browser for the modern web.

Ladybird uses a [multi-process architecture](Documentation/ProcessArchitecture.md) with a main UI process,
WebContent renderer processes, and helper processes for tasks such as networking, image decoding, compositing and media.

Documents from different sites run in separate renderer processes, each sandboxed from the rest of the system.
Image decoding and network connections are done out of process, separately for each site, to be more robust against
malicious content.

At the moment, many core library support components are inherited from SerenityOS:

- LibWeb: Web rendering engine
- LibJS: JavaScript engine
- LibWasm: WebAssembly implementation
- LibCrypto/LibTLS: Cryptography primitives and Transport Layer Security
- LibHTTP: HTTP/1.1 client
- LibGfx: 2D Graphics Library, Image Decoding and Rendering
- LibUnicode: Unicode and locale support
- LibMedia: Audio and video playback
- LibCore: Event loop, OS abstraction layer
- LibIPC: Inter-process communication

## How do I run this?

Download the alpha release for Linux or macOS from [ladybird.org](https://ladybird.org/download/).

To build it yourself, see the [build instructions](Documentation/BuildInstructionsLadybird.md).

Ladybird runs on Linux, macOS, Windows (with WSL2), and many other \*Nixes.

## How do I read the documentation?

Code-related documentation can be found in the [documentation](Documentation/) folder.

## Get in touch and participate!

Join [our Discord server](https://discord.gg/nvfjVJ4Svh) to participate in issue and development discussions.

Please read [Getting involved with Ladybird](Documentation/GettingStartedContributing.md) if you're new to Ladybird and want to help.

Before opening an issue, please see the [issue policy](CONTRIBUTING.md#issue-policy) and the [detailed issue-reporting guidelines](ISSUES.md).

The project participation guidelines can be found in [`CONTRIBUTING.md`](CONTRIBUTING.md).

## License

Ladybird is licensed under a 2-clause BSD license.
