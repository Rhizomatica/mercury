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

See [SignPath docs](https://about.signpath.io/documentation/) — the GitHub
integration page and the artifact-configuration reference.
