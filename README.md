# Roblox para PS5 (homebrew)

Ejecuta el cliente **Android** de Roblox en una PS5 con homebrew, con tu propia copia del juego (APK o
XAPK). Esta app **no incluye Roblox**: tú pones el archivo.

*English below.*

## Instalación

1. Instala la app desde **Prospero Store** (o descomprime `PPSA26384.zip` en `/data/homebrew/` y
   regístrala con ShadowMountPlus).
2. Consigue el XAPK (o APK) de Roblox para Android, versión **arm64**.
   Probado con **Roblox 2.748.1527**; las versiones más nuevas deberían funcionar, pero no están probadas.
3. Copia el archivo a la consola, en **`/data/hydroid/games/`** (créala si no existe), por FTP o con tu
   herramienta de archivos. El nombre del archivo da igual.
4. Abre la app.

Pon el juego en `/data/hydroid/games/` y no dentro de la carpeta de la app: Prospero Store reemplaza esa
carpeta al actualizar la app y el archivo se perdería. Si hay varias versiones del archivo, se usa la
más nueva.

## Tus datos

La sesión, los ajustes y la caché de Roblox se guardan en `/data/android-fast/games/`, fuera de la
carpeta de la app, y se conservan al actualizarla. Para empezar de cero, borra esa carpeta.

## Rendimiento y límites conocidos

- La primera vez que abres el juego tarda más: el código ARM se traduce para el procesador de la PS5, y
  esa traducción se guarda para los siguientes arranques.
- Los juegos ligeros van a 55-60 fps; los muy pesados pueden quedarse en 30.
- Dos sonidos de la interfaz de Roblox no se cargan.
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

# Roblox for PS5 (homebrew)

Runs the **Android** Roblox client on a PS5 with homebrew, from your own copy of the game (APK or XAPK).
Roblox is **not included**.

1. Install the app from **Prospero Store** (or unzip `PPSA26384.zip` into `/data/homebrew/` and register
   it with ShadowMountPlus).
2. Get the **arm64** Roblox XAPK (or APK) for Android. Tested with **2.748.1527**.
3. Copy it to **`/data/hydroid/games/`** on the console (any file name).
4. Start the app.

Keep the game file in `/data/hydroid/games/`, not in the app's folder: Prospero Store replaces that
folder when it updates the app. Your sign-in, settings and cache live in `/data/android-fast/games/` and
survive updates. First start is slower (ARM code is translated, then cached). Light games run at
55-60 fps, very heavy ones may stay at 30. This is not an official client; using it may break Roblox's
terms of use.

Roblox is a trademark of Roblox Corporation. This project is not affiliated with Roblox or Sony and
contains no Roblox or Sony files. License: GPL-3.0.
