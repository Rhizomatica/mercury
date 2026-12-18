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
