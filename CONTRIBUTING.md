# Contributing

Bugs and board reports: open an
[issue](https://github.com/gahingwoo/wddm-mali/issues/new/choose). Running it
on another RK3588 board:
[docs/RK3588-OTHER-BOARDS.md](docs/RK3588-OTHER-BOARDS.md).

## Pull requests

- One topic per pull request, against `main`.
- Sign off every commit (`git commit -s`) with your name and a working email
  address. The `Signed-off-by` line says you may submit the code under this
  repository's licence: the
  [Developer Certificate of Origin](https://developercertificate.org/).
- Say whether it was tested on a board: which board, which Windows build,
  what you ran and what you saw. "Not tested on a board" is fine, but write
  it down.
- If code or register values come from somewhere else (Linux, Mesa, a
  manual), name the source in the commit message.
- Add new registry settings to [docs/SETTINGS.md](docs/SETTINGS.md). New
  behaviour that could cost someone their picture is off by default.
- If you change docs, run `python3 tools/check-docs`.

You stay the author of your commits when they are merged.

CI builds and test-signs the driver; you need no local Windows toolchain. The
package to test is the `wddm-mali-g52-driver-arm64` artifact of the CI run,
and its `INSTALL.txt` has the steps.
