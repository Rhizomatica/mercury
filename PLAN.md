# PLAN: Flatpak de Mercury

Rama: `ci/flatpak` (desde `mercuryv2`, commit base 9cef5e93). Ver SPEC.md.

## Tareas

- [x] T1 metadatos: desktop, metainfo e icono 512×512 en `packaging/flatpak/`.
      Evidencia: `desktop-file-validate` exit 0; `appstreamcli validate --no-net` "Validation was successful" (metainfo renderizado con @VERSION@=1.9.28, @DATE@=2026-01-01); icono 512 x 512 generado desde mercury-ui.png (1024 x 1024) con un reductor en Go stdlib fuera del repo.
- [ ] T2 manifiesto: `packaging/flatpak/org.rhizomatica.mercury.yml` con hamlib 4.7.2, libgpiod 2.2.1, libsodium, hidapi y `make fyne-ui`.
      Comprobación: `flatpak-builder` de SPEC criterio 2 termina en x86_64.
- [ ] T3 bundle: exportar a repo y `flatpak build-bundle`.
      Comprobación: `flatpak install --user` del bundle y `flatpak run org.rhizomatica.mercury -V`.
- [ ] T4 workflow `.github/workflows/linux-flatpak.yml` (x86_64 y aarch64).
      Comprobación: YAML válido y ejecución en GitHub Actions al hacer push (no local).
- [ ] T5 integración en `.github/workflows/release.yml` con la entrada `build_flatpak`.
      Comprobación: YAML válido y revisión de que el job depende del workflow nuevo.

## Estado y decisiones

- Entorno: `org.flatpak.Builder`, `org.freedesktop.Platform//25.08`, `org.freedesktop.Sdk//25.08` y `org.freedesktop.Sdk.Extension.golang//25.08` instalados a nivel usuario (remote `flathub` añadido con `--user`). Se quitan con `flatpak uninstall --user`.
- Siguiente paso: T2 (manifiesto). El reductor de icono no está en el repo; el icono sí.

## Problemas y correcciones

- (ninguno todavía)
