# RCA: `fatal: unable to read tree` on a checkout whose HEAD is on no ref

## Problem

`.github/workflows/linux-flatpak.yml` checks out
`github.event.pull_request.head.sha`, which leaves a detached HEAD on a
commit that no ref contains. `build.sh` head mode renders
`commit: <HEAD>` for the mercury module's git source, and the build
stops after the five library modules:

    fatal: unable to read tree (<commit>)
    Error: module mercury: Child process exited with code 128

A release build hits the same wall: it checks out
`needs.bump.outputs.sha`, also a bare SHA. So does
`workflow_dispatch` on a SHA. A push run passes, because there the
same commit is on `ci/flatpak`.

## Chain of why

1. Why does the Flatpak build fail? flatpak-builder cannot check out
   the rendered commit of the mercury module.
2. Why can it not? It does not read this checkout directly: it fetches
   it into its own clone, with `fetch = +refs/*:refs/*` (see
   `.flatpak-builder/build/mercury-1/.git/config`), and that clone
   ends with zero refs and without the commit
   (`git cat-file -t <commit>` reports "could not get object info").
3. Why is the commit missing from that clone? The refspec transfers
   only objects reachable from refs.
4. Why is the commit on no ref? `actions/checkout` with `ref: <sha>`
   fetches by SHA and detaches; a detached HEAD is not a ref under
   `refs/`.
5. Why did head mode render such a commit? The packaging
   documentation defined head mode as "the checked-out commit from
   the local repository" and never stated that the Flatpak git source
   delivers commits only through refs, so `build.sh` never checked
   reachability, and no local run could fail: a local run always has
   a branch.

Root cause: the head-mode source contract omitted the reachability
requirement of the Flatpak git source.

## Correction

`build.sh` head mode publishes `refs/mercury-flatpak-build/head` when
no ref contains HEAD, and deletes it on exit, leaving the checkout as
it was. `packaging/flatpak/README.md` states the requirement under
"Source modes".

## Prevention

The ref is published whenever HEAD is on no ref, so every pull request
and every release build now takes the previously broken path: a later
change that drops it fails CI on the next PR instead of failing the
next release. To reproduce the condition locally:

    mkdir /tmp/fp && git -C /tmp/fp init
    git -C /tmp/fp fetch /path/to/mercury <sha>
    git -C /tmp/fp checkout --detach FETCH_HEAD
    cd /tmp/fp && packaging/flatpak/build.sh --render-only > rendered.yml
    flatpak run org.flatpak.Builder --user --repo=repo build rendered.yml

# RCA: bundled libraries shipped without their licence texts

## Problem

The bundle redistributes hamlib, libgpiod, libsodium, hidapi and fftw3f,
but `/app/share/licenses/org.rhizomatica.mercury/` held only `LICENSE`
and `LICENSE-freedv`. The libraries installed their texts into
`/share/doc`, which the `cleanup:` lists of those modules delete.

## Chain of why

1. Why is a licence missing? The mercury module installs its own two
   texts and nothing else; the library modules put theirs in
   `/share/doc`, and their `cleanup:` lists remove that directory
   because nothing reads it at runtime.
2. Why did the build and the review of the bundle pass? A missing text
   is invisible to a smoke test, and the AppImage script copies
   `LICENSE-freedv` by hand, which made the licence step look complete.
3. Why did the packaging contract allow it? The README named Mercury's
   two texts and said nothing about the libraries the bundle
   redistributes.

Root cause: the packaging contract covered Mercury's own licences only,
not those of the libraries the bundle ships.

## Correction

Each library module installs its texts in `post-install` into
`/app/share/licenses/org.rhizomatica.mercury/`; the README lists them.

## Prevention

`post-install` runs after `make install`, so a `cleanup:` edit cannot take a
licence away with the rest of `/share/doc`, and a new bundled library is a new
`post-install` line in the module that adds it, beside the README list that
says which files ship.

# RCA: received files lost when the download folder is localised

## Problem

`defaultBroadcastRxDir()` looked for a folder literally named
`~/Downloads`. A desktop whose download folder is `~/Transferências` or
`~/Téléchargements` fell through to the home directory, which inside the
Flatpak sandbox is temporary, so every received broadcast file was gone
when the app exited.

## Chain of why

1. Why are the files lost? They are written under the sandbox home
   directory, which Flatpak discards when the app exits.
2. Why under the sandbox home? The candidate list had no other entry:
   `~/Downloads` did not exist, so the function returned the home
   directory.
3. Why was `~/Downloads` the only candidate? The name was assumed
   instead of read. The directory is whatever `user-dirs.dirs` says;
   only its English default happens to be called `Downloads`.
4. Why was the assumption never caught? The fallback is silent and
   works on a developer's machine, where the home directory is
   persistent and usually has a `Downloads`.
5. Why does reading the configured directory not close the sandbox
   case? Flatpak 1.12 exports neither `XDG_DOWNLOAD_DIR` nor the host's
   `user-dirs.dirs`, so a sandboxed app still has no name for the
   granted directory: only the bind mount at its host path carries it.

Root cause: the receive folder was derived from a folder name instead of
from the XDG download directory the desktop configures, and the sandboxed
app had no other way to learn that directory's name.

## Correction

`xdgDownloadDir()` reads `XDG_DOWNLOAD_DIR`, then
`$XDG_CONFIG_HOME/user-dirs.dirs` with `$HOME` expanded; `~/Downloads`
follows, and inside Flatpak `sandboxDownloadMount()` reads
`/proc/self/mountinfo` for the granted directory, which appears as a bind
mount directly under the home directory. The README states the order.

## Prevention

`broadcast_rxdir_test.go` covers a localised name, a braced `$HOME`, an
absolute path, the sandbox mount and both fallbacks, so a change that drops
the lookup fails the unit test instead of losing files on a localised
desktop. `make fyne-ui-test` runs the package's tests in the Linux UI job of
`build.yml`; before that target no workflow ran them.
