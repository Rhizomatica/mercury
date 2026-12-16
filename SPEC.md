# SPEC: paquete Flatpak de Mercury

## Objetivo

Mercury publica un paquete Flatpak `org.rhizomatica.mercury` para Linux x86_64 y aarch64,
construido en CI de forma análoga al AppImage. El paquete contiene `mercury-ui`
(GUI con el motor modem embebido), se ejecuta sobre `org.freedesktop.Platform//26.08`
y se distribuye como fichero `Mercury-<version>-<arch>.flatpak` adjunto a la release de GitHub.
El manifiesto cumple además las condiciones técnicas para una futura submission a Flathub:
build sin red, fuentes declaradas con URL pública y fuente de la aplicación por tag.

## Entra

- Manifiesto `packaging/flatpak/org.rhizomatica.mercury.yml`. Compila `mercury-ui` con `make fyne-ui`.
- Módulos fijados por versión y SHA-256 para las libs que el runtime no trae: hamlib 4.7.2, libgpiod 2.2.1, libsodium 1.0.22, hidapi 0.16.0, fftw3f 3.3.10.
- Dependencias de Go declaradas como fuentes con URL pública en `packaging/flatpak/go.mod.yml`
  (generadas con `flatpak-go-mod` de flatpak-builder-tools), con su `modules.txt`.
  El build compila con `-mod=vendor` y sin acceso a red.
- La fuente de la aplicación es el repositorio upstream por tag `v<versión>` y commit,
  resueltos por `packaging/flatpak/build.sh` desde `common/mercury_version.h`.
  El script falla si el tag no existe.
- Desktop file, metainfo y icono 512×512 en `packaging/flatpak/`.
- Workflow `.github/workflows/linux-flatpak.yml`: x86_64 en `ubuntu-24.04`, aarch64 en `ubuntu-24.04-arm`.
  Construye con `flatpak-builder --repo`, crea el bundle con `flatpak build-bundle` y sube el `.flatpak` como artefacto.
- Job `flatpak` en `release.yml`, controlado por la entrada `build_flatpak`. Adjunta los `.flatpak` a la release.
- Permisos de la app: sockets Wayland y X11 (fallback), DRI, PulseAudio, red en ejecución
  y `--device=all` para tarjetas de sonido, puertos serie, GPIO y dispositivos hidraw de PTT.
  No hay portal de Flatpak para esos dispositivos.

## Queda fuera

- La submission a Flathub. Empieza cuando el PR esté aceptado y fusionado en Rhizomatica/mercury.
- Cambios en el modem, la GUI o el flujo de AppImage.
- Firma del `.flatpak`.

## Terminado cuando

1. `appstreamcli validate --no-net` y `desktop-file-validate` pasan sobre los metadatos del paquete.
2. En un directorio temporal nuevo (nunca uno existente), `flatpak-builder --user --repo=<tmp>/repo <tmp>/build packaging/flatpak/org.rhizomatica.mercury.yml` termina sin error en x86_64. Después, `flatpak build-bundle <tmp>/repo <tmp>/Mercury-<version>-x86_64.flatpak org.rhizomatica.mercury stable` genera el bundle.
3. Tras instalar el bundle en una instalación aislada (`FLATPAK_USER_DIR` temporal), `flatpak run org.rhizomatica.mercury -V` imprime "Rhizomatica Mercury Version".
4. `linux-flatpak.yml` pasa en GitHub Actions para x86_64 y aarch64. No es verificable en local.

## Supuestos pendientes de verificar

- `release.yml` de `mercuryv2` no tiene job de AppImage (sólo existe en `origin/ci/linux-appimage`). El job Flatpak se añade sin depender de él.
- La prueba de arranque GUI (X11/Wayland) no se ha ejecutado en local: el host no tiene
  Xvfb ni Weston. Se traslada al workflow de CI, como en el flujo AppImage.
- La versión de Go de la extensión `golang//26.08` satisface `go 1.26.9` de `go.mod`.

## Hechos verificados

- Flathub ofrece `org.freedesktop.Platform` 26.08 como última rama, con SDK y extensión
  `org.freedesktop.Sdk.Extension.golang` 26.08 (consulta a `https://dl.flathub.org/repo/`).
- El SDK 25.08 trae OpenSSL 3.5.9, FFTW 3.3.10 (sólo doble precisión), libpulse, alsa, libusb-1.0,
  wayland-client, x11, gl y libudev. Faltan hamlib, libgpiod, libsodium, hidapi y fftw3f.
- hamlib 4.7.2 y libgpiod 2.2.1 tienen los mismos SHA-256 que usa el AppImage; los tarballs
  oficiales descargados coinciden con esos hashes.
- `flatpak-builder` 1.4.12 está disponible vía `org.flatpak.Builder` (instalado a nivel usuario).
- `mercury-ui` acepta `-V`: la instalación aislada del bundle imprime
  "Rhizomatica Mercury Version 1.9.28 (git c336566a)" con exit 0.
- La extensión `golang//26.08` trae Go 1.27.5, que cumple `go 1.26.9` de `go.mod`.
- La aplicación usa PulseAudio y ALSA para audio; serie (`/dev/ttyUSB*`), GPIO
  (`/dev/gpiochip*`) y CM108 (`/dev/hidraw*`) para PTT; el TNC TCP escucha en `INADDR_ANY`
  y la UI se conecta a hosts elegidos por el usuario.

## Decisiones

- (default) Rama base `mercuryv2`. El AppImage no se fusiona en esta rama.
- Runtime `org.freedesktop.Platform//26.08` con SDK y `org.freedesktop.Sdk.Extension.golang//26.08`.
- Sin red durante el build. Las dependencias de Go se declaran como fuentes.
- Red en ejecución: necesaria para el TNC TCP y las conexiones salientes de la UI.
- `--device=all`: necesario para serie, GPIO y hidraw; sin alternativa de portal.
- (default) La CI llama a `flatpak-builder` directamente. No usa acciones de terceros.
- (default) Publicación: artefacto del workflow y adjunto a la release de GitHub.
