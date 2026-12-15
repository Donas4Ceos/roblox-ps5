# Roblox para PS5 (homebrew)

Ejecuta el cliente **Android** de Roblox en una PS5 con homebrew. El paquete contiene el motor.
Si falta el juego (o hay una versión nueva), al abrir la aplicación se descarga automáticamente y se
verifica su firma oficial antes de usarlo.

*English below.*

## Instalación

1. Instala la app desde **Prospero Store** (o descomprime `PPSA26384.zip` en `/data/homebrew/` y
   regístrala con ShadowMountPlus).
2. Abre la app con conexión a Internet:
   - Por defecto, `update.txt` descarga e instala automáticamente la última versión de Roblox
     (`base` + `config.arm64_v8a` + `config.x86_64`) desde
     `Roblox-DeployHistory-Updates/android-runner`, verificando la firma criptográfica oficial de
     Roblox (`v2/v3/v3.1`) en cada APK antes de aplicarlo.
   - Si ya tienes una versión instalada, el actualizador la mantiene al día automáticamente.
   - Si desactivas `update.txt` (escribiendo `off` en `/data/hydroid/update.txt`) y no hay ningún APK
     instalado, la app usa como respaldo la descarga única de **arm64 2.748.1527** desde APKPure
     (con comprobación de tamaño y SHA-256).
3. Para instalar o actualizar a mano, copia tus APK / split APKs o XAPK de Roblox a
   **`/data/hydroid/games/`** por PS5 Upload.

Pon el juego en `/data/hydroid/games/` y no dentro de la carpeta de la app: Prospero Store reemplaza esa
carpeta al actualizar la app y el archivo se perdería. Si hay varias versiones, se usa la más nueva.

## Arquitectura: x86-64 nativo (60 fps) y respaldo ARM64

- **Selección automática (sin configurar nada):** si existe un split `config.x86_64` en
  `/data/hydroid/games/` (o `/data/hydroid/x86/libroblox.so`), el motor extrae `lib/x86_64/libroblox.so`
  directamente en la PS5 y ejecuta Roblox **de forma nativa en x86-64 a 58–60 fps constantes**
  (sin traducción JIT de ARM).
- **Respaldo automático a ARM64:** si no hay librería `x86_64` disponible (por ejemplo, sin conexión o
  con un XAPK solo `arm64-v8a`), el motor cae automáticamente al modo **ARM64 (dynarmic)** sin errores.
- **Cómo elegir arquitectura manualmente** (creando o editando `data/tools.txt` o
  `data/games/com.roblox.client/tools.txt` dentro de la carpeta de la app):
  - `NoX86Native` o `ForceArm64` — fuerza **ARM64 (dynarmic)** aunque exista `libroblox.so` x86-64.
  - `X86Native /ruta/libroblox.so` — usa una librería x86-64 en una ruta personalizada.
  - `X86Native trace` — activa el registro de llamadas de imports (solo depuración).

## Opciones y personalización

- **Actualizador (`/data/hydroid/update.txt`):** tiene prioridad sobre el `update.txt` incluido en la
  app y sobrevive a actualizaciones de la app.
  - Escribe `off` para desactivar las actualizaciones automáticas.
  - Escribe `github <dueño>/<repo>` para usar otro repositorio de releases compatible.
  - Opcionalmente añade `cert <sha256>` para confiar en otro certificado de firma.
- **Vibración del DualSense:** soporte nativo de `HapticService` y `HapticEffect` de Roblox en ambos
  motores del DualSense. Respeta el ajuste **Vibration** del menú Quick (`L3 + R3`); escribe
  `NoRbxHaptics` en `data/tools.txt` para desactivarla solo en Roblox.
- **Idioma automático:** Roblox recibe el idioma configurado en el sistema de la PS5.
- **Otros ajustes en `data/tools.txt`:** `NoRbxPerfFlags` (desactiva los 24 FastFlags de PS5),
  `NoRbxCache` (desactiva la caché en RAM de hasta 1 GiB).

## Novedades

- **Ejecución nativa x86-64 a 58–60 fps** con auto-extracción de `config.x86_64` en la PS5, respaldo
  automático a ARM64 y **hooks dinámicos sin offsets fijos** (re-enlace de mando al volver al Home y
  desactivación del ahorro a 1 fps en reposo compatibles entre actualizaciones de Roblox).
- **Sin congelamientos al salir de un juego (`ramdb`):** `rbx-storage.db` y su WAL operan en RAM con
  guardado secuencial en segundo plano y volcado limpio al cerrar el juego (`Close Game`). El regreso al
  Home baja de 7–110 s a **< 50 ms** y las imágenes del menú cargan de inmediato sin corromper la base
  de datos.
- **Vibración DualSense nativa** mediante `HapticProtocol` y `nativeUpdateMobileHapticsState`.
- **Actualizador verificado por firma APK v2/v3/v3.1** y soporte de split APKs sueltos (`base`,
  `config.arm64_v8a`, `config.x86_64`).
- **Roblox reconoce la PS5**: ve su GPU (`PlayStation 5 GPU`) y 16 GB de memoria, más 24 FastFlags de
  rendimiento y caché en RAM (`rbx-cache`, hasta 1 GiB).
- **Menos latencia de I/O**: `/proc` y `/sys` en RAM, filtro de `.log`, corrección de fuga de puertos
  `AAudio`, liberación parcial de reservas de memoria virtual y reconexión automática del mando.

## Tus datos

La sesión, los ajustes y la caché de Roblox se guardan en `/data/android-fast/games/`, fuera de la
carpeta de la app, y se conservan al actualizarla. Para empezar de cero, borra esa carpeta.

## Límites conocidos

- Dos sonidos de la interfaz de Roblox no se cargan.
- **El chat de voz no está corregido todavía.** El motor aún no lee el micrófono de la PS5.
- Algunas experiencias protegidas por retos anti-bot / Play Integrity (`challengedByGcs`) pueden ser
  rechazadas por el servidor de Roblox.
- No es un cliente oficial. Usarlo puede ir contra las condiciones de uso de Roblox: tú decides si lo
  usas con tu cuenta.

## Cómo está hecho

La app es un motor que ejecuta juegos Android en la PS5 (Hydroid), configurado para Roblox. Código en
`src/`; compilación en [BUILD.md](BUILD.md); para armar el zip de la app, `tools/make_release.sh`;
pruebas unitarias en PC (ASan + UBSan) con `sh tests/run.sh`.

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

# Roblox for PS5 (homebrew)

Runs the **Android** Roblox client on a PS5 with homebrew. The engine package does not include Roblox.

## Installation

1. Install the app from **Prospero Store** (or unzip `PPSA26384.zip` into `/data/homebrew/` and register
   it with ShadowMountPlus).
2. Start the app with an Internet connection:
   - By default, `update.txt` automatically downloads the latest Roblox splits
     (`base` + `config.arm64_v8a` + `config.x86_64`) from
     `Roblox-DeployHistory-Updates/android-runner` and cryptographically verifies each APK's official
     Roblox signing certificate (`v2/v3/v3.1`) before installing.
   - If you disable `update.txt` (write `off` in `/data/hydroid/update.txt`) and no APK is present, the
     loader falls back to the one-time **arm64 2.748.1527** XAPK download from APKPure (verified by
     size and SHA-256).
3. For manual installs or updates, copy your Roblox APK / split APKs or XAPK to **`/data/hydroid/games/`**.

Keep game files in `/data/hydroid/games/`, not inside the app folder (Prospero Store replaces the app
folder on updates). Your sign-in, settings and cache live in `/data/android-fast/games/`.

## Architecture: Native x86-64 (60 fps) & Automatic ARM64 Fallback

- **Automatic selection (zero config):** When a `config.x86_64` split is present in `/data/hydroid/games/`
  (or `/data/hydroid/x86/libroblox.so` exists), the loader extracts `lib/x86_64/libroblox.so` on-console
  and runs Roblox **natively on PS5's x86-64 CPU at 58–60 fps** (no ARM translation overhead).
- **Automatic ARM64 fallback:** If no x86-64 library is available (e.g., offline or ARM64-only XAPK),
  the loader falls back cleanly to **ARM64 (dynarmic)**.
- **Manual architecture override** (in `data/tools.txt` or `data/games/com.roblox.client/tools.txt`
  inside the app folder):
  - `NoX86Native` or `ForceArm64` — force **ARM64 (dynarmic)** even if an x86-64 library is present.
  - `X86Native /custom/path/libroblox.so` — load a custom x86-64 library path.
  - `X86Native trace` — enable import call tracing (debugging only).

## Options & Features

- **Updater (`/data/hydroid/update.txt`):** Overrides the bundled `update.txt` and survives app updates.
  Write `off` to disable automatic updates, or `github <owner>/<repo>` to point to another compatible
  release repository.
- **DualSense Haptics:** Native support for Roblox `HapticService` and `HapticEffect` waveforms on both
  DualSense motors. Follows the Quick menu (`L3 + R3`) **Vibration** toggle; put `NoRbxHaptics` in
  `data/tools.txt` to disable only in Roblox.
- **No post-leave freezes (`ramdb`):** Keeps `rbx-storage.db` and its WAL in memory with sequential
  background snapshots and a clean synchronous flush on `Close Game`, reducing return-to-Home stalls
  from 7–110 s to **< 50 ms** with zero DB corruption across restarts.
- **Version-independent dynamic hooks:** Automatically rebinds gamepad/input to the Home `DataModel`
  after leaving an experience and prevents Roblox's 1 fps idle throttle across Roblox updates without
  hardcoded offsets.
- **PS5 identity & caching:** Exposes the PS5 GPU and 16 GB RAM, applies 24 PS5 performance FastFlags
  (`NoRbxPerfFlags` to disable), keeps up to 1 GiB of read cache in RAM (`NoRbxCache` to disable), and
  passes the PS5 system locale to Roblox.
- **Known limits:** Voice chat is not implemented yet (PS5 microphone not wired), and some experiences
  gated by Roblox anti-bot / Play Integrity challenges (`challengedByGcs`) may be rejected by the server.

This is not an official client; using it may break Roblox's terms of use. Roblox is a trademark of
Roblox Corporation. This project is not affiliated with Roblox or Sony and contains no Roblox or Sony
files. License: GPL-3.0 ([LICENSE](LICENSE)).
