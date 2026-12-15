# Roblox para PS5 — x86-64 Nativo (homebrew)

Ejecuta el cliente **Android** de Roblox **nativamente en x86-64** en una PS5 con homebrew (sin traducción JIT de ARM64, con respaldo automático a ARM64/dynarmic si hace falta). El paquete contiene solo el motor: no incluye archivos de Roblox ni de Sony.

*English below.*

## Instalación (sin crear carpetas a mano)

**No necesitas crear ninguna carpeta manualmente en tu PS5:** la app crea automáticamente todas las rutas que necesita al primer arranque (`/data/hydroid/`, `/data/hydroid/games/`, `/data/hydroid/x86/`, `/data/android-fast/games/` y `/data/homebrew/PPSA26384/data/`).

1. Instala la app descomprimiendo `PPSA26384.zip` en `/data/homebrew/` (y regístrala con ShadowMountPlus) o actualízala encima de tu instalación previa.
2. Abre la app con conexión a Internet:
   - **Instalación nueva:** descarga automáticamente la última versión de Roblox (`base` + `config.x86_64` + `config.arm64_v8a`) desde `Roblox-DeployHistory-Updates/android-runner`, verificando la firma criptográfica oficial de Roblox (APK Signature Scheme v2/v3/v3.1) antes de instalarla.
   - **Si ya tenías una versión ARM64 (`01.001.000` / `01.002.000`):** migra automáticamente a x86-64 conservando tu cuenta y ajustes. Cuando `libroblox.so` x86-64 carga correctamente, un **limpiador automático** elimina los archivos residuales de ARM64 (`apk-lib/` ~118 MB, `warm_blocks.txt` ~8 MB, `apk/` desempaquetados, `games/old/` y bundles `.xapk` viejos) liberando ~270–450 MB en `/data` sin tocar tu sesión ni tus datos.
   - **Sin conexión / fallo de GitHub:** si ya tenías ARM64 arranca esa versión sin romperse; en instalación nueva intenta el respaldo de APKPure (`2.748.1527` ARM64, verificado por SHA-256).
3. Para instalar o actualizar a mano, copia los APK de Roblox (`base` + `config.x86_64`, o un XAPK) en **`/data/hydroid/games/`** por PS5 Upload.

Pon el juego en `/data/hydroid/games/` y no dentro de la carpeta de la app: actualizar la app reemplaza `/data/homebrew/PPSA26384/` y el archivo se perdería. Si hay varias versiones, se usa la más nueva.

## Rutas en la PS5 (todas se crean automáticamente)

| Ruta en la PS5 | Qué guarda | Se crea sola |
|---|---|---|
| `/data/homebrew/PPSA26384/` | Binarios y recursos del homebrew (`eboot.bin`, `sce_sys/`, `data/`) | Al descomprimir `PPSA26384.zip` |
| `/data/hydroid/games/` | APKs de Roblox descargados o copiados manualmente | Sí, al arrancar |
| `/data/hydroid/x86/` | `libroblox.so` x86-64 extraído del split `config.x86_64` + `version.txt` | Sí, al arrancar |
| `/data/hydroid/com.roblox.client.datadir` | Recuerda la carpeta de datos al cambiar de versión de APK | Sí, al arrancar |
| `/data/hydroid/update.txt` | Opcional: fuente de actualizaciones (`off` o `github owner/repo`) | Sí, desde Quick menu |
| `/data/hydroid/language.txt` | Opcional: forzar idioma (p. ej. `es-419`); si no existe usa el de la PS5 | Opcional |
| `/data/android-fast/games/<juego>/` | Cuenta (`rbx_session.dat`), ajustes, caché y caché de shaders Vulkan | Sí, al arrancar |

## Modo x86-64 nativo vs ARM64 y opciones (`tools.txt`)

- **Por defecto:** `X86Native` y `RamDb` (atómico 100 % a prueba de cortes) están **activados automáticamente**.
- **Comparativa medida en PS5 (Roblox `2.750.2046`, mismo hardware y datos):**
  - Carga del menú Home: **~0,9 s** en x86-64 nativo vs **~11 s** en ARM64 (dynarmic).
  - Juegos pesados (p. ej. *Rivals* `17625359962` / 5vs5 `117398147513099`, *Roba un huevo* `107778070777162`): **55–60 fps estables** en x86-64 vs **7–30 fps** con pausas JIT de hasta 20 s en ARM64.
- **Opciones en `/data/homebrew/PPSA26384/data/tools.txt`** (o en `data/games/com.roblox.client/tools.txt`, una por línea):
  - `NoX86Native` (o `ForceArm64`): fuerza el modo ARM64 (dynarmic).
  - `NoRamDb`: desactiva el respaldo en RAM de `rbx-storage.db`.
  - `NoRbxHaptics`: desactiva la vibración del DualSense.
  - `NoRbxPerfFlags`: desactiva los FastFlags de rendimiento para PS5.
  - `NoRbxCache`: desactiva la caché de lectura en memoria (hasta 1 GiB).

## Novedades en 01.003.000 (fork Donas4Ceos x86-64 nativo)

- **Ejecución nativa x86-64 independiente de versión (`X86Native` por defecto):** escáner dinámico de syscalls Linux en `libroblox.so` (sin offsets fijos; probado en `2.749.1427` y `2.750.2046` con 16/16 aciertos y 0 falsos positivos) y resolución dinámica de `UserInput` para que el mando siga respondiendo al volver al Home en cualquier versión.
- **Migración y limpiador automático de ARM64:** al instalar por primera vez o actualizar desde `01.001`/`01.002` ARM64, descarga los splits x86-64 firmados y limpia los archivos ARM64 obsoletos (`apk-lib/`, `warm_blocks.txt`, `apk/`, `games/old/`, `.xapk` viejos) una vez que x86-64 cargó con éxito.
- **Base de datos en RAM 100 % atómica (`RamDb` por defecto):** protocolo ping-pong en dos fases (`.ramA`/`.ramB` + manifiesto `.ramdb` con checksum FNV-1a). Nunca sobrescribe `rbx-storage.db` en sitio mientras juegas y recupera limpiamente tras cortes de luz o cierres forzados (probado con ASan/UBSan y `app_kill` en PS5).
- **Cierre limpio desde el Quick menu:** *Close game* usa `sceSystemServiceLoadExec("exit", NULL)` en lugar de `_exit(0)`, eliminando el aviso de error `CE-108255-1` de la PS5 y el marcador falso de fallo al reiniciar.
- **Sin caída a 1 fps por inactividad:** re-fija `RenderingThrottleDelayInMS` aunque el recargador dinámico de Roblox intente restaurarlo a los ~120 s.
- **Roblox se actualiza solo cuando hace falta** (o manualmente desde *Quick menu → Roblox updates*: *Auto*, *Off*, *Next start*), con pantalla gráfica de progreso, comprobación `mobile-client-version` y verificación de firma oficial de Roblox.
- **Vibración del DualSense** para experiencias con háptica de Roblox.
- **Idioma automático de la PS5**, reconexión automática del mando tras teletransportes, caché persistente de pipelines Vulkan y correcciones de audio, red y `/proc` en memoria.

## Novedades en 01.002.000

- **Salir de una experiencia al menú ya no deja el mando sin respuesta**, y el menú vuelve antes: en
  las pruebas, el tiempo hasta que el menú se dibuja bajó de unos 21 s a entre 1 y 7 s. A veces
  todavía tarda bastante más; se sigue investigando.
- **Menos tirones al cargar**: los archivos de caché de Roblox se guardan también en memoria (hasta
  1 GiB) y las escrituras de caché ya no bloquean las lecturas. En el primer minuto de una experiencia,
  el peor grupo de 256 aperturas de archivo pasó de 6,6 s a 0,15 s.
- **Roblox reconoce la PS5**: ve su GPU y 16 GB de memoria en lugar de los de un móvil, así que usa sus
  niveles altos de memoria y texturas.
- **Ajustes de carga para la PS5** (FastFlags de Roblox): más descargas de recursos en paralelo, más
  presupuesto de texturas y mayor distancia de carga de modelos y terreno, para que aparezcan menos
  texturas en blanco. Escribe `NoRbxPerfFlags` en `data/tools.txt` para desactivarlos.
- **Descarga automática del juego, solo la primera vez**: si no encuentra Roblox, la app descarga la
  versión probada desde APKPure, comprueba su tamaño y su SHA-256 y la guarda en `/data/hydroid/games/`.
  En los siguientes arranques usa ese archivo, sin volver a descargarlo.
- Menos escrituras en disco mientras juegas: el registro y la lista de bloques de arranque se escriben
  por lotes.

## Tus datos

La sesión, los ajustes y la caché de Roblox se guardan en `/data/android-fast/games/`, fuera de la
carpeta de la app, y se conservan al actualizarla. Para empezar de cero, borra esa carpeta.

## Rendimiento y límites conocidos

- La primera vez que abres el juego tarda más: el código ARM se traduce para el procesador de la PS5, y
  esa traducción se guarda para los siguientes arranques.
- Los juegos ligeros van a 55-60 fps; los muy pesados pueden quedarse en 30.
- Dos sonidos de la interfaz de Roblox no se cargan.
- **El chat de voz no está corregido todavía.** El motor aún no lee el micrófono de la PS5. Que
  funcione es una de las próximas metas del proyecto.
- La caché de lectura de Roblox usa hasta 1 GiB adicional si hay al menos 4 GiB libres (384 MiB con
  3 GiB libres; con menos, se apaga).
  Escribe `NoRbxCache` en `data/tools.txt` dentro de la app para desactivarla al reiniciar.
  En `android.log`, las líneas `rbx-cache` indican memoria, aciertos y descartes.
- Si el servidor de Roblox deja de aceptar esta versión, la app descarga la nueva al abrirla otra vez
  (ver 01.003.000). La versión nueva no está probada en la PS5 de antemano.
- No es un cliente oficial. Usarlo puede ir contra las condiciones de uso de Roblox: tú decides si lo
  usas con tu cuenta.

## Cómo está hecho

La app es un motor que ejecuta juegos Android en la PS5 (Hydroid), configurado para Roblox. Código en
`src/`; compilación en [BUILD.md](BUILD.md); para armar el zip de la app, `tools/make_release.sh`.

Construido sobre [dynarmic](https://github.com/lioncash/dynarmic) (JIT de ARM) ·
[FalsoJNI](https://github.com/v-atamanenko/FalsoJNI) (JNI) ·
Mesa ([OpenGL](https://github.com/darkxex/ps5-opengl), [RADV Vulkan](https://github.com/mihawk-99/PS5_Vulkan)) ·
[ANGLE](https://chromium.googlesource.com/angle/angle) · [astc-encoder](https://github.com/ARM-software/astc-encoder) ·
[FFmpeg](https://ffmpeg.org) · [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) · [Boost](https://www.boost.org) ·
[stb](https://github.com/nothings/stb) · [Android NDK](https://developer.android.com/ndk) ·
el `libc.prx` generado de [ps5-native-app-boilerplate](https://github.com/blackbearreloaded/ps5-native-app-boilerplate) (GPL-3.0-or-later).
Fuentes: [Outfit](https://github.com/Outfitio/Outfit-Fonts) y [Noto Sans CJK](https://github.com/notofonts/noto-cjk) (SIL OFL) ·
íconos: [Hugeicons](https://hugeicons.com) (MIT) · certificados raíz de Mozilla, como los distribuye
[curl](https://curl.se/docs/caextract.html) (MPL-2.0).

Roblox es una marca de Roblox Corporation. Este proyecto no está afiliado a Roblox ni a Sony, y no
contiene archivos de Roblox ni de Sony.

Licencia: GPL-3.0 ([LICENSE](LICENSE)).

---

# Roblox for PS5 — Native x86-64 (homebrew)

Runs the **Android** Roblox client **natively in x86-64** on a homebrew PS5 (no ARM64 JIT translation overhead, with automatic ARM64/dynarmic fallback). The engine package does not include any Roblox or Sony files.

## Install (zero manual folders required)

**You do not need to create any folders manually on the PS5:** the app creates all required paths automatically on first launch (`/data/hydroid/`, `/data/hydroid/games/`, `/data/hydroid/x86/`, `/data/android-fast/games/`, and `/data/homebrew/PPSA26384/data/`).

1. Unzip `PPSA26384.zip` into `/data/homebrew/` and register it with ShadowMountPlus (or overwrite an existing install).
2. Launch the app with internet access:
   - **Fresh install:** automatically downloads the latest Roblox release (`base` + `config.x86_64` + `config.arm64_v8a`) from `Roblox-DeployHistory-Updates/android-runner`, verifying Roblox's official APK Signature Scheme v2/v3/v3.1 certificate before installing.
   - **Upgrading from ARM64 (`01.001.000` / `01.002.000`):** automatically migrates to x86-64 while preserving your account and settings. Once x86-64 `libroblox.so` loads cleanly, an **automatic ARM64 cleaner** removes obsolete ARM64 files (`apk-lib/` ~118 MB, `warm_blocks.txt` ~8 MB, unpacked `apk/`, `games/old/`, and superseded `.xapk` bundles), freeing ~270–450 MB on `/data` without touching your login or saves.
   - **Offline / fallback:** existing ARM64 installs keep working seamlessly; fresh installs fall back to the SHA-256-verified APKPure ARM64 build if GitHub is unreachable.
3. For manual installs or updates, copy Roblox APKs (`base` + `config.x86_64`, or an XAPK) into **`/data/hydroid/games/`**.

**New in 01.003.000 (Donas4Ceos native x86-64 fork)**

- **Version-independent native x86-64 (`X86Native` on by default):** dynamic Linux syscall scanner for `libroblox.so` (no hardcoded version offsets; verified 16/16 with 0 false positives on both `2.749.1427` and `2.750.2046`) and dynamic `UserInput` resolver so the gamepad keeps working after returning to Home across Roblox updates.
  - Measured on PS5 (`2.750.2046`): Home loads in **~0.9 s** (vs **~11 s** ARM64) and heavy experiences (*Rivals* `17625359962` / 5v5 `117398147513099`, `107778070777162`) run at **55–60 fps** (vs **7–30 fps** with up to 20 s dynarmic JIT stalls on ARM64).
- **Automatic ARM64 migration & cleanup** on first boot or upgrade from `01.001`/`01.002`.
- **100% crash-safe atomic in-RAM database (`RamDb` on by default):** 2-phase ping-pong staging (`.ramA`/`.ramB` + FNV-1a checksummed `.ramdb` manifest) that never overwrites `rbx-storage.db` in place and recovers cleanly after power loss or forced kills.
- **Clean PS5 exit from Quick menu:** uses `sceSystemServiceLoadExec("exit", NULL)` instead of `_exit(0)`, avoiding the PS5 `CE-108255-1` crash dialog.
- **Idle 1 fps throttle fix:** re-clamps `RenderingThrottleDelayInMS` even when Roblox's dynamic reloader resets it at ~120 s.
- **Auto-updater with graphical progress bar**, `mobile-client-version` check, Quick menu *Roblox updates* (*Auto* / *Off* / *Next start*), **DualSense haptics**, **PS5 system locale**, persistent Vulkan pipeline cache, and `/proc` in-memory reads.
- **Opt-out switches in `data/tools.txt`:** `NoX86Native` / `ForceArm64` (force ARM64 dynarmic), `NoRamDb`, `NoRbxHaptics`, `NoRbxPerfFlags`, `NoRbxCache`.

**New in 01.002.000**

- Leaving an experience no longer leaves the controller unresponsive, and the menu comes back sooner:
  in testing, the time until the menu draws went from about 21 s to 1-7 s. It can still take much
  longer at times; this is still being worked on.
- Fewer stutters while loading: Roblox's cache files are also kept in memory (up to 1 GiB), and cache
  writes no longer block reads. In the first minute of an experience, the worst group of 256 file opens
  went from 6.6 s to 0.15 s.
- Roblox sees the PS5's GPU and 16 GB of memory instead of a phone's, so it uses its high memory and
  texture tiers.
- PS5 loading settings (Roblox FastFlags): more asset downloads in parallel, a bigger texture budget and
  a longer model and terrain streaming distance, for fewer blank textures. Put `NoRbxPerfFlags` in
  `data/tools.txt` to turn them off.
- The game is downloaded only once: if Roblox is missing, the app downloads the tested version from
  APKPure, checks its size and SHA-256 and keeps it in `/data/hydroid/games/`. Later starts use that file.
- Fewer disk writes while playing: the log and the start-up block list are written in batches.
- **Voice chat is not fixed yet.** The engine does not read the PS5's microphone yet. Getting it to
  work is one of the project's next goals.

Keep the game file in `/data/hydroid/games/`, not in the app's folder: Prospero Store replaces that
folder when it updates the app. Your sign-in, settings and cache live in `/data/android-fast/games/` and
survive updates. First start is slower (ARM code is translated, then cached). Light games run at
55-60 fps, very heavy ones may stay at 30. This is not an official client; using it may break Roblox's
terms of use.

Roblox is a trademark of Roblox Corporation. This project is not affiliated with Roblox or Sony and
contains no Roblox or Sony files. License: GPL-3.0.
