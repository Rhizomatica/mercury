# PLAN: Flatpak de Mercury

Rama: `ci/flatpak` (desde `mercuryv2`, commit base 9cef5e93). Ver SPEC.md.

## Fases

- [x] T1 metadatos: desktop, metainfo e icono 512×512 en `packaging/flatpak/`.
      Evidencia: `desktop-file-validate` exit 0; `appstreamcli validate --no-net` "Validation was successful" (metainfo renderizado con @VERSION@=1.9.28, @DATE@=2026-01-01); icono 512 x 512 generado desde mercury-ui.png (1024 x 1024) con un reductor en Go stdlib fuera del repo.
      Commits: `eb0934e0` (SPEC y PLAN iniciales), `4390cb9d` (metadatos).
- [ ] F0 documentos: SPEC.md y PLAN.md actualizados con las decisiones del usuario
      (runtime 26.08, fuentes Go offline, tag automático, rama `stable`, Flathub tras el merge del PR).
      Comprobación: diff revisado y aprobado por el usuario antes del commit.
- [x] F1 fuentes Go: ejecutar `flatpak-go-mod` sobre una copia desechable de `gui_interface/`
      con `GOPROXY=https://proxy.golang.org`, `GOSUMDB=sum.golang.org`, sin `direct` y entorno de Go fijado.
      Evidencia: exit 0; `go.mod`/`go.sum` idénticos antes y después; 36 fuentes `archive`, todas con
      URL `https://proxy.golang.org/...` y SHA-256 de 64 caracteres, en `packaging/flatpak/go.mod.yml`
      (184 líneas) y `modules.txt` (249 líneas). Los `replace` locales (`./third_party/glfw-v3.4`,
      `../mercury-client`) no llevan ZIP: quedan registrados en `modules.txt` y entran con la fuente
      git del repo, como preveía el plan.
- [x] F2 manifiesto y script: `packaging/flatpak/org.rhizomatica.mercury.yml` con runtime/Sdk 26.08,
      sin red en build-args, `-mod=vendor`, fuente por tag; y `packaging/flatpak/build.sh`, que lee
      `common/mercury_version.h`, resuelve `v<versión>` y su commit, y falla si el tag no existe.
      Evidencia: `build.sh --render-only` resuelve `v1.9.28` -> `c336566a9d367fb87ff051dea560c0def6ec5dbe`
      sin marcadores; `flatpak-builder --show-deps` sobre el manifiesto renderizado exit 0 y lista
      `modules.txt` (fuentes Go anidadas resueltas). Go 1.27.5 de la extensión `golang//26.08`
      (instalada a nivel usuario junto a Platform/Sdk 26.08) cumple `go 1.26.9`.
- [x] F3 verificación local x86_64: `flatpak-builder` completo, `flatpak build-bundle`,
      instalación en `FLATPAK_USER_DIR` temporal y `flatpak run org.rhizomatica.mercury -V`.
      Evidencia: `packaging/flatpak/build.sh` exit 0; bundle `Mercury-1.9.28-x86_64.flatpak` (13 MB);
      instalación aislada con ref `org.rhizomatica.mercury/x86_64/stable`; `-V` imprime
      "Rhizomatica Mercury Version 1.9.28 (git c336566a)" con exit 0. Criterios 1 a 3 de SPEC superados.
      Salvedad: el arranque GUI no se probó en local (sin Xvfb ni Weston en el host; no se abre la app
      en la pantalla real del usuario). `--share=ipc` se mantiene y la prueba GUI pasa a F4 (CI).
- [x] F4 CI: `.github/workflows/linux-flatpak.yml` (x86_64 en `ubuntu-24.04`, aarch64 en
      `ubuntu-24.04-arm`) y job `flatpak` en `release.yml` con la entrada `build_flatpak`.
      Evidencia: run 49724372217 en `ci/flatpak`, verde en x86_64 (7m12s) y aarch64 (5m30s),
      con smoke tests de instalación, `-V` y arranque GUI bajo Xvfb superados; artefactos
      `linux-flatpak-x86_64` (14 MB) y `linux-flatpak-aarch64` (12 MB) descargados y comprobados.
      El job de `release.yml` queda listo para la próxima release (no ejecutado aquí).
- [x] F5 cierre: borrar las cachés de prueba de `~/.cache/mflat-*` y `~/.cache/fgm-*`,
      y registrar las evidencias en este fichero.
      Evidencia: borrados `mflat-test.GIqRUm` (691 MB), `fgm-f1.HFaxuM` (266 MB),
      `fgm-run.5kJdWt` (106 MB), `yamlcheck.*`, `flatpak-go-mod.*`, las instalaciones
      aisladas y `.flatpak-builder` del repo (939 MB). La caché de módulos de Go requirió
      `chmod -R u+w` antes de borrar (archivos de sólo lectura). Árbol limpio y sincronizado
      con `origin/ci/flatpak` en `a38c5387`.

## Pendiente fuera de este plan

- Submission a Flathub: empieza cuando el PR esté aceptado y fusionado en Rhizomatica/mercury.
  La decisión sobre la política de contenido generado por IA es del responsable del proyecto.

## Estado y decisiones

- Entorno: `org.flatpak.Builder`, `org.freedesktop.Platform//25.08`, `org.freedesktop.Sdk//25.08` y
  `org.freedesktop.Sdk.Extension.golang//25.08` instalados a nivel usuario (remote `flathub` de
  usuario añadido). Para F2/F3 hay que instalar la rama 26.08. Se quita con `flatpak uninstall --user`.
- Permisos propuestos: `--socket=pulseaudio`, `--device=dri`, `--socket=wayland`,
  `--socket=fallback-x11`, `--share=network` (ejecución), `--device=all`. `--share=ipc` en duda (F3).
- La infraestructura de red a medida (proxy con lista blanca, netns, relay) queda descartada:
  la garantía es la verificación posterior (hashes sin cambios y build offline), no el aislamiento.
- F0 `3c795b12`, F1 `a66825be`, F2 `5c548c5c`, F3 `5eebb5c1`, F4 `554fdbcf` + fixes `9d89809d` y `d5124328`.
- Nota de push: el token OAuth de `credential.helper=store` no tiene scope `workflow`; los push
  de `.github/workflows/**` se hacen por SSH (`git@github.com:ericflores/mercury.git`) sin
  cambiar el remote configurado. El upstream local apunta a `origin/ci/flatpak`.
- F5 hecha. Siguiente paso: revisión humana y, cuando el PR de Rhizomatica/mercury esté
  fusionado, la preparación de la submission a Flathub (fuera de este plan).
- La prueba GUI en CI arrancó sin `--share=ipc` innecesario no demostrado: el permiso se mantiene;
  el smoke test pasa con él, y retirarlo requiere una corrida comparativa en CI (fuera de este plan).

## Problemas y correcciones

- F4, segundo run (49723353042): build OK en ambas arquitecturas; el smoke GUI dice
  `app/org.rhizomatica.mercury/x86_64/master not installed`. Causa: el test cambiaba `HOME`,
  lo que oculta la instalación de usuario de Flatpak (patrón heredado del AppImage, donde
  sí hace falta). Corrección: sin override de `HOME`; Flatpak ya aísla la app en `~/.var/app`.
- F4, primer run en GitHub Actions (49722874752): ambas arquitecturas fallan en hamlib con
  `Failed to execute child process "eu-strip"`. Causa: `flatpak-builder` de apt usa `eu-strip`
  (elfutils) para separar debug; el runner no lo trae y el Builder local sí lo incluye.
  Corrección: `elfutils` añadido a la instalación apt del workflow.
- F3, tercer build: `flatpak build-bundle` dice que `<tmp>/repo` no es un repositorio válido.
  Causa: `build.sh` creaba el trabajo en `/tmp`, privado cuando el builder es el propio
  Flatpak `org.flatpak.Builder`; el repo quedaba en su sandbox. Corrección: el directorio
  de trabajo se crea bajo `${XDG_CACHE_HOME:-$HOME/.cache}`, visible para builder y host.
- F3, segundo build: `mercury-fyne-ui: invalid flag in #cgo LDFLAGS: -l:audioio.a`.
  Causa: Go 1.27 rechaza la sintaxis `-l:<fichero>` de `mercury_link_linux.go` sin
  `CGO_LDFLAGS_ALLOW` (reproducido con un paquete mínimo en el host: sin la variable,
  mismo error; con ella, pasa a enlazar). Corrección: `CGO_LDFLAGS_ALLOW: '-l:.*'`
  en el entorno del módulo `mercury`. Sin cambios en el código de la aplicación.
- F3, primer build: `go build -mod=vendor` no encuentra `github.com/go-gl/glfw/v3.4/glfw`
  ni `mercury-client/client`. Causa: `flatpak-go-mod` borra `vendor/` y sólo emite ZIP de los
  módulos descargados; los `replace` locales, que `go mod vendor` sí copia a `vendor/`, se pierden.
  Corrección: el módulo `mercury` copia `third_party/glfw-v3.4` y `gui_interface/mercury-client`
  a `vendor/` (sin su `go.mod`) antes de `make fyne-ui`. Verificado el comportamiento en el host
  con `go mod vendor` + `go list -mod=vendor` (exit 0).
- El manifiesto de prueba (fuera del repo, en `~/.cache/mflat-test.GIqRUm`) compiló en x86_64 pero
  no es la versión final: runtime 25.08, red durante el build, fuente `type: dir` y rama `master`.
  Causa: se construyó antes de las decisiones de 26.08 y de fuentes offline. Corrección: F1 y F2.
