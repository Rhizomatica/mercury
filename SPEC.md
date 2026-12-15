# SPEC: paquete Flatpak de Mercury

## Objetivo

Mercury publica un paquete Flatpak `org.rhizomatica.mercury` para Linux x86_64 y aarch64,
construido en CI de forma análoga al AppImage. El paquete contiene `mercury-ui`
(GUI con el motor modem embebido), se ejecuta sobre `org.freedesktop.Platform//25.08`
y se distribuye como fichero `Mercury-<version>-<arch>.flatpak` adjunto a la release de GitHub.

## Entra

- Manifiesto `packaging/flatpak/org.rhizomatica.mercury.yml`. Compila `mercury-ui` con `make fyne-ui`.
- Módulos fijados por versión y SHA-256 para las libs que el runtime no trae: hamlib 4.7.2, libgpiod 2.2.1, libsodium, hidapi.
- Desktop file, metainfo y icono 512×512 en `packaging/flatpak/`.
- Workflow `.github/workflows/linux-flatpak.yml`: x86_64 en `ubuntu-24.04`, aarch64 en `ubuntu-24.04-arm`. Construye con `flatpak-builder --repo`, crea el bundle con `flatpak build-bundle` y sube el `.flatpak` como artefacto.
- Job `flatpak` en `release.yml`, controlado por la entrada `build_flatpak`. Adjunta los `.flatpak` a la release.
- Permisos de la app: sockets Wayland y X11 (fallback), DRI, PulseAudio, `--device=all` para tarjetas de sonido y PTT serie/USB.

## Queda fuera

- Publicación en Flathub (repositorio aparte, revisión externa).
- Cambios en el modem, la GUI o el flujo de AppImage.
- Firma del `.flatpak`.

## Terminado cuando

1. `appstreamcli validate --no-net` y `desktop-file-validate` pasan sobre los metadatos del paquete.
2. En un directorio temporal nuevo (nunca uno existente), `flatpak-builder --user --repo=<tmp>/repo <tmp>/build packaging/flatpak/org.rhizomatica.mercury.yml` termina sin error en x86_64. Después, `flatpak build-bundle <tmp>/repo <tmp>/Mercury-<version>-x86_64.flatpak org.rhizomatica.mercury stable` genera el bundle.
3. Tras `flatpak install --user <bundle>`, `flatpak run org.rhizomatica.mercury -V` imprime "Rhizomatica Mercury Version". (Pendiente: que `mercury-ui` acepte `-V`.)
4. `linux-flatpak.yml` pasa en GitHub Actions para x86_64 y aarch64. No es verificable en local.

## Supuestos pendientes de verificar

- `release.yml` de `mercuryv2` no tiene job de AppImage (sólo existe en `origin/ci/linux-appimage`). El job Flatpak se añade sin depender de él.
- `-V` sale del banner de `common/mercury_cli.c`. Que `mercury-ui` lo acepte como argumento está pendiente de comprobar con el criterio 3.
- hamlib 4.7.2 y libgpiod 2.2.1 usan las mismas versiones y SHA-256 que el AppImage. libsodium y hidapi aún no están fijados.

## Hechos verificados

- El SDK `org.freedesktop.Sdk//25.08` trae Go 1.27.3 (extensión `golang//25.08`). `go.mod` pide `go 1.26.9`, así que lo cumple.
- El SDK trae OpenSSL 3.5.9, FFTW 3.3.10, libpulse, alsa, libusb-1.0, wayland-client, x11, gl y libudev. Faltan hamlib, libgpiod, libsodium y hidapi.
- `flatpak-builder` 1.4.12 está disponible vía `org.flatpak.Builder` (instalado a nivel usuario).

## Decisiones

- (default) Rama base `mercuryv2`. El AppImage no se fusiona en esta rama.
- (default) Runtime `org.freedesktop.Platform//25.08` con SDK y `org.freedesktop.Sdk.Extension.golang//25.08`.
- (default) Descarga de módulos Go durante el build (`--share=network`). Un bundle propio no exige fuentes offline; Flathub sí.
- (default) La CI llama a `flatpak-builder` directamente. No usa acciones de terceros.
- (default) Publicación: artefacto del workflow y adjunto a la release de GitHub. Sin Flathub.
