# SignPath code signing (OSS program)

Signing the Windows binaries through the [SignPath](https://signpath.io) open
source program: no cloud-cert login gymnastics, no secrets beyond one API
token, and the certificate itself never leaves SignPath's HSM.

Status: **production.** SignPath Foundation issued the release certificate
(December 2026). `release.yml` signs with SignPath by default (signing policy
`release-signing`); every signing request waits for a maintainer's approval
in the SignPath portal. The Certum SimplySign flow (`code-signing/sign.sh`)
stays as the fallback: run the release with *signer* = `certum`.
`signpath-test.yml` still signs with the test certificate (policy
`test-signing`), to try changes without a release.

The artifact configurations restrict the product name to `Mercury HF Modem`.
The Makefile stamps that name and the release version into `mercury.exe`
and `mercury-ui.exe` (`windows-installer/version.rc.in`), and
`installer.iss` into the installer, so all three carry the same product name
and version.

```
artifact-configs/mercury-windows.xml   artifact configuration: ZIP with mercury.exe + mercury-ui.exe
artifact-configs/mercury-setup.xml     artifact configuration: ZIP with mercury-setup.exe (installer)
../../.github/workflows/signpath-test.yml   the trial workflow
```

## One-time setup (portal, done by a maintainer with the OSS org invite)

1. **Accept the SignPath organization invitation** (from the approval email).

2. **Trusted Build System**: Organization → add *Trusted Build System* →
   **GitHub.com**. Link it to the project in the next step.

3. **Project + signing policy**: create project `mercury` and a signing
   policy (e.g. `test-signing`) that uses the test certificate.

4. **Artifact configurations**: in the project, add two artifact
   configurations and paste the XML from `artifact-configs/`:
   - `mercury-windows` ← `mercury-windows.xml`
   - `mercury-setup`  ← `mercury-setup.xml`
   (Alternative: upload a sample ZIP of the two exes and let SignPath
   generate the config, then review it.)

5. **API token**: in the SignPath portal create an API token for a user with
   *submitter* permission on the project/policy.

6. **GitHub repo secret**: add the token as `SIGNPATH_API_TOKEN`
   (Settings → Secrets and variables → Actions).

7. **Workflow placeholders**: replace `<ORGANIZATION_ID>`, `<PROJECT_SLUG>`
   and `<POLICY_SLUG>` in `.github/workflows/signpath-test.yml` with the real
   portal values (visible in the portal; project slug is what you named it).

8. **SignPath GitHub App** (recommended): install
   [SignPath](https://github.com/apps/signpath) on the Rhizomatica org with
   access to `mercury`. Required if we later enable source/build policies;
   it also improves the origin-verification signal for the OSS review.

## Run the trial

- Actions → *SignPath test* → **Run workflow** on the `signpath-test` branch.
  - Sign only the two exes: leave *build_installer* off.
  - Also sign the installer: tick *build_installer* (needs Wine + Inno; the
    signed payloads are staged into the installer before the Setup.exe is
    submitted for signing).
- Expected: two (or three) `signpath-signed` / `signpath-setup-signed`
  artifacts whose signatures verify with `osslsigncode`. Chain validation
  will fail for the self-signed test cert — that is expected.

## Production certificate (portal, once)

1. Create the signing policy `release-signing` in project `mercury`, using
   the production certificate, with manual approval and the approvers named
   in the README's *Code signing policy* section (MFA on for everyone).
2. Link it to the *GitHub.com* trusted build system, like `test-signing`.
3. Update the two artifact configurations with the XML in
   `artifact-configs/` (it now restricts the product name).
4. Make sure the `SIGNPATH_API_TOKEN` user may submit to `release-signing`.

The release workflow's *Sign Windows binaries (SignPath)* job then submits
the two programs, waits for the approval, re-packs the zip, builds the
installer from the signed programs and submits it for a second approval.
Each wait is up to two hours.

## Approving a release's signing requests (person or AI agent)

A release run sends **two** requests to SignPath, one after the other, and
each waits up to two hours for an approval by one of the approvers on
`release-signing` (Rafael, Pedro):

| # | Artifact configuration | GitHub artifact of the run | Contents |
|---|---|---|---|
| 1 | `mercury-windows` | `windows-signpath-unsigned` | `mercury.exe`, `mercury-ui.exe` |
| 2 | `mercury-setup` | `windows-installer-unsigned` | `mercury-setup.exe`, built from the signed programs |

Request 2 only appears after request 1 is approved and signed (about 5
minutes later). SignPath also emails the approvers when a request waits.

An AI agent with a browser tool (Claude in Chrome, Playwright, Kimi or
another browser agent) can do the approvals for the person cutting the
release. The rules below are what make that safe.

### Rules for an agent

- **It works in the approver's own, already signed-in browser.** The person
  signs in to SignPath (Google login, with 2-factor) and, for Playwright,
  starts a headed browser with a persistent profile
  (`launchPersistentContext(userDataDir, { headless: false })`) and signs in
  there once. The agent never types a password, a 2-factor code or a token.
- **It approves only requests it has checked** (below) **against the release
  run the person asked about.** Anything that doesn't match: stop and ask;
  never approve "to see what happens", never deny someone else's request.
- **It changes nothing else in the portal:** no signing-policy, artifact-
  configuration, user or token changes. Those are a maintainer's job and
  are described above.

### Steps

1. **Find the release run and its unsigned artifact's hash.**

   ```sh
   gh -R Rhizomatica/mercury run list --workflow release.yml --limit 3
   RUN=<run id>
   gh api repos/Rhizomatica/mercury/actions/runs/$RUN/artifacts \
     --jq '.artifacts[] | select(.name | test("unsigned")) | "\(.name) \(.digest)"'
   gh -R Rhizomatica/mercury run view $RUN --json headSha,headBranch,url
   ```

2. **Open the request.** Signing requests:
   `https://app.signpath.io/Web/d1c3b645-94b2-48ac-95fa-b72a652f3578/SigningRequests`.
   The newest row with status *Waiting for approval* links to the request's
   details page.

3. **Check every field on the details page** before approving:

   | Field | Must be |
   |---|---|
   | Project / Signing policy | `mercury` / `release-signing` |
   | Artifact configuration | `mercury-windows` (request 1) or `mercury-setup` (request 2) |
   | Submitted by | `CI builds` |
   | Status | *Waiting for approval* |
   | Source code | `https://github.com/Rhizomatica/mercury.git`, the run's branch and commit (`headSha`) |
   | Build | GitHub, `.github/workflows/release.yml`; its details link to this run (`.../actions/runs/$RUN`) |
   | SHA-256 | the GitHub artifact's `digest` from step 1, without the `sha256:` prefix |

   The page's text can be read in one go instead of from a screenshot, for
   example with this in the page (Claude in Chrome `javascript_tool`,
   Playwright `page.evaluate`):

   ```js
   const t = document.body.innerText;
   ({ status: (t.match(/Signing request status\s+([^\n]+)/) || [])[1],
      config: (t.match(/Artifact configuration\s+([^\n]+)/) || [])[1],
      sha256: (t.match(/SHA-256: ([0-9a-f]+)/) || [])[1],
      by:     (t.match(/Submitted by\s+([^\n]+)/) || [])[1] })
   ```

4. **Approve:** the *Approve signing request* button
   (Playwright: `page.getByRole('button', { name: 'Approve signing request' })`).
   The status moves to *In progress*, then *Completed*.

5. **Wait for request 2** and repeat steps 1-4 for `mercury-setup`.

6. **Check the result** once the run's sign job is green: the job already
   verifies the three signatures against the pinned root. To check by hand:

   ```sh
   gh -R Rhizomatica/mercury run download $RUN -n windows-installer-signed -D signed
   osslsigncode verify -in signed/Mercury_*_Setup.exe \
     -CAfile code-signing/signpath/globalsign-code-signing-root-r45.pem \
     -TSA-CAfile /etc/ssl/certs/ca-certificates.crt
   ```

   Expect signer *SIGNPATH FOUNDATION*, "Signature verification: ok".

### When something fails

| Symptom | Cause | What to do |
|---|---|---|
| Request status *Failed*, "unexpected product name" | the binary's version information doesn't match the artifact configuration (Inno Setup pads its strings to 60 characters) | fix the Makefile/`installer.iss` or the configuration in the repo, have a maintainer paste it into the portal, then `gh run rerun $RUN --failed` |
| Submit step: "does not have sufficient privileges" | `SIGNPATH_API_TOKEN` isn't the `CI builds` user's token | a maintainer resets the secret |
| Sign step timed out | nobody approved within two hours | `gh -R Rhizomatica/mercury run rerun $RUN --failed`: it submits a new request |
| Verify step: chain error | the pinned root changed or expired | compare with GlobalSign's published Code Signing Root R45 before replacing the `.pem` |

See [SignPath docs](https://about.signpath.io/documentation/) — the GitHub
integration page and the artifact-configuration reference.
