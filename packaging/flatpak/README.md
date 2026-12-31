# Mercury Flatpak packaging

Build and workflow notes for the Linux Flatpak bundles
(`org.rhizomatica.mercury`). User installation instructions live in the
main README under "Install via Flatpak on Linux".

## Building

    packaging/flatpak/build.sh [--render-only]

`build.sh` renders `org.rhizomatica.mercury.yml` into
`packaging/flatpak/.rendered.XXXXXX.yml` (next to the template, so the
relative file sources resolve), builds with flatpak-builder in a
temporary directory and leaves `Mercury-<version>-<arch>.flatpak` in
the repository root.

## Source modes

- `head` (default, `MERCURY_FLATPAK_SOURCE=head`): build the
  checked-out commit from the local repository. No tag is resolved,
  so CI and release builds work before the `v<version>` tag exists
  (`release.yml` creates it only in its final job) and a PR build
  tests the commit under test. Uncommitted changes are not included;
  commit first.

  The builder reads the source through its own clone, fetched with
  the refspec `+refs/*:refs/*`, so it receives only commits that a
  ref points at. head mode renders `commit: <HEAD>`; when HEAD is
  detached and no ref contains it (a pull request checkout, or
  `workflow_dispatch` on a bare SHA), that fetch cannot deliver the
  commit and the build stops with `fatal: unable to read tree
  (<commit>)`. head mode therefore publishes
  `refs/mercury-flatpak-build/head` for the duration of the build and
  deletes it afterwards, leaving the checkout as it was.
- `tag`: build tag `v<version>` from upstream. Kept only for preparing
  a future Flathub manifest, whose sources must be the tagged
  release. CI and releases never use it.

The version comes from `MERCURY_VERSION` when set (release builds pass
the `bump` job's version input), else from
`common/mercury_version.h`. Release builds check out the exact bump
commit SHA the `bump` job outputs, not the mutable `mercuryv2` ref.

## Dependencies

C libraries the runtime lacks (hamlib, libgpiod, libsodium, hidapi,
fftw3f) are pinned by version and SHA-256 in the manifest; hamlib and
libgpiod match the AppImage versions and hashes, and libgpiod comes
from `cdn.kernel.org`. Go dependencies are declared in `go.mod.yml`
(public proxy.golang.org sources generated with flatpak-go-mod);
the build uses `-mod=vendor` with `GOPROXY=off`, so it needs no
network. The local replace targets (`third_party/glfw-v3.4`,
`../mercury-client`) have no ZIP source: the mercury module copies
them into `vendor/` during its build. If `go.mod` changes, regenerate
`go.mod.yml` and `modules.txt` and commit both.

FFTW is built per-arch with SIMD (`--enable-sse2 --enable-avx
--enable-avx2` on x86_64, `--enable-neon` on aarch64); FFTW selects
codelets at runtime, so older CPUs still work.

## Sandbox and runtime files

- `--device=all` passes sound cards and serial/GPIO/CM108 PTT devices
  through (Flatpak has no portal for them); it already includes
  `dri`, so no separate `--device=dri`.
- `--filesystem=xdg-download` gives the app the host download
  directory, whose name is localised (`~/Transferências`,
  `~/Téléchargements`) and therefore cannot be guessed from the home
  directory. The default broadcast receive directory is the one
  `XDG_DOWNLOAD_DIR` or `user-dirs.dirs` names, then `~/Downloads`,
  then, inside Flatpak, the single unambiguous directory the mount gives
  access to: flatpak 1.12 exports neither the variable nor the host
  `user-dirs.dirs`, and bind-mounts the granted directory at its own
  path, so the entry under the home directory is the name. If more than
  one non-hidden directory is mounted directly under `$HOME` (for
  example, via `flatpak override`), `sandboxDownloadMount()` returns
  none rather than guessing. When no unambiguous host download folder is
  available (for example, when the desktop's download folder is `$HOME`
  itself), Flatpak builds fall back to a persistent per-app directory:
  `$XDG_DATA_HOME/downloads`
  (`~/.var/app/org.rhizomatica.mercury/data/downloads`), or
  `~/.local/state/mercury/downloads` if `XDG_DATA_HOME` is unset,
  instead of ephemeral `$HOME`, so received files survive exit.
- `--persist=.local/state` with `--unset-env=XDG_STATE_HOME` keeps
  state on Flatpak < 1.13 as well.
- The Fyne UI is built with `FYNE_UI_TAGS=flatpak`, so its file
  dialogs use the desktop portal and can see host files.
- Configuration is the sandbox path
  `~/.var/app/org.rhizomatica.mercury/config/mercury/mercury.ini`;
  the in-app hint detects Flatpak via `/.flatpak-info`.

## Cleanup and shared files

Each bundled library module strips what the app never runs at
runtime: headers, `.la` files, pkg-config files, man pages, the
bundled `rigctld`/`rotctl` clients (the app links Hamlib as a library
and talks TCP to a user-run rigctld) and `fftwf-wisdom`. `flatpak-builder` automatically installs each
bundled library module's licence texts under
`/app/share/licenses/org.rhizomatica.mercury/<module>/`, alongside
Mercury's `LICENSE` and `LICENSE-freedv`.

The `.desktop` and `.metainfo.xml.in` files are canonical under
`packaging/appimage/` and shared with the AppImage build; the
manifest references them as `../appimage/…` with
`dest: packaging/flatpak`, so the install paths are unchanged.
Editing either file must trigger both builds: the Flatpak workflow's
path filters mirror the AppImage workflow's list, including
`packaging/appimage/**`.

## Verification

- `MERCURY_VERSION=<next version> packaging/flatpak/build.sh
  --render-only` must succeed before that version's tag exists.
- CI installs the bundle, runs `mercury-ui -V`, and starts the GUI
  under Xvfb (`.github/workflows/linux-flatpak.yml`).
- Manually: install the bundle, receive a broadcast file (also with
  no host `~/Downloads`), restart the app, and check the file, the
  configuration and the logs survived; pick a host file outside
  `~/Downloads` through the portal dialog.