# Traspaso: Roblox x86-64 nativo en PS5 (X86Native)

Documento para que otra persona o IA continúe el trabajo. Fecha: 2026-12-15. Idioma del usuario: español.
Detalle de cada prueba y arreglo, en orden: `docs/CAMBIOS-FORK.md` (secciones "Etapa 6" en adelante).

## 1. Qué es esto

- **Hydroid** (este repo, fork `donas4ceos/roblox-ps5` de `OdobGames/roblox-ps5`) es un homebrew de PS5. Ejecuta APKs de Android: la CPU ARM se traduce con dynarmic, la parte Java con FalsoJNI más `src/java_layer.c` y los gráficos con Mesa/RADV Vulkan. App en la consola: `PPSA26384`.
- **X86Native**: en vez de traducir el `libroblox.so` ARM64, carga el **`libroblox.so` x86-64 de Android** (versión 2.749.1427) y lo ejecuta directo en la CPU AMD de la PS5. Pasó de 10–15 fps (ARM) a **58–60 fps** dentro del juego.
- Lo que queda en medio es una capa que contesta lo que Roblox le pide a "Android": la libc bionic, los syscalls Linux, JNI, Vulkan, AAudio, ALooper y GameActivity, traducidos a la PS5 (FreeBSD).
- No se puede compilar Roblox para PS5: el motor es cerrado. La versión de Windows necesitaría emular Windows, además de Hyperion. La x86-64 de Android es la mejor base.

## 2. Rama, reglas y entorno

- Rama: `claude/project-thread-ofm1cy`. Push: `git push -q origin claude/project-thread-ofm1cy`. El aviso "moved to Donas4Ceos" no afecta.
- **No abrir PR sin preguntar.** Los cambios exclusivos del fork (`update.txt` y la vibración DualSense de Roblox en `ca730e4`) **no** van a `ZiZc3/Hydroid` ni al proyecto original.
- Documentar cada prueba y arreglo en `docs/CAMBIOS-FORK.md`. El usuario también lleva su bóveda Obsidian (`ROBLOX_PS5/ROBLOX_PS5.md`).
- Checks antes de cada commit:
  - `sh tests/run.sh` (6 suites; `tests/test_x86_imports.c` incluye `src/x86_imports.c` entero con stubs);
  - `bash tools/check-fixes.sh` (debe decir "todo en su sitio");
  - sintaxis: `clang -fsyntax-only -Wall -I src -I third_party/FalsoJNI -I third_party/stb -I <vulkan-headers>/include src/<archivo>.c`. Los headers de Vulkan se clonan de `KhronosGroup/Vulkan-Headers`. `arm_cpu.cpp` no se puede revisar sin dynarmic.
- Compilación real: en el WSL del usuario (Ubuntu 24.04) con `title/build-title.sh`. Usar `clang-18`; el script ya lo prefiere, porque un clang 22 del PATH rompe `arm_imports.c` con errores de `__va_list_tag`.

## 3. Cómo se prueba en la PS5 (automatizado)

- PS5 en `192.168.1.25` (CFI-1215B, FW 13.20). En la PC Windows del usuario está **ps5upload** con su MCP.
- Una sesión **Remote Control** en la PC (carpeta `C:\Users\ceos\Documents\PROYECTOS\ROBLOX_PS5`) hace de vigilante. Con cada commit nuevo de la rama: compila en WSL, respalda el eboot actual en la PS5 como `eboot.bin.<commit>`, sube el nuevo, abre Roblox, espera 2–4 min, baja los logs y reporta. **Basta con hacer push.**
- Logs en la PS5: `/data/homebrew/PPSA26384/android.log` y `trace.txt` (CRASH y STALL). Copias en la PC: `C:\Users\ceos\Documents\PROYECTOS\roblox-ps5-diag\android-NN-x86nativeNN.log`.
- Configuración por juego: `/data/homebrew/PPSA26384/data/games/com.roblox.client/tools.txt`.
  - Actual: **`X86Native notrace`**, sin `SyncLog`.
  - `X86Native [ruta] [notrace]`: activa el modo x86. `notrace` quita el anillo que registra cada import (lo usa el reporte de CRASH, pero cuesta un `lock xadd` por llamada).
  - `SyncLog`: escribe cada línea del log al instante (lento; solo para buscar cierres).
  - `X86Prof`: muestreo de CPU por SIGPROF; ver la sección 6.
  - `NoPipelineCache`: apaga la caché de pipelines de Vulkan.
  - `X86Diag`: fuerza el diagnóstico pesado del vigilante de frames en cada atasco.
  - `RbxSlowStartup` / `RbxFreshSettings`: desactivan las optimizaciones de carga del Home (`35ca8f3`).
  - `RbxDisconnectOnCursor`: vuelve al desconectado viejo del mando al pasar a cursor (`0ee8067`).
  - `NoRbxHaptics`: apaga la vibración del DualSense en Roblox (`ca730e4`).
  - `NoRbxHomeRebind`: reservado; el experimento `UpdateSurfaceApp` de `dfa473d` se reemplazó por el re-enlace de `UserInput` en `32487be`.
- La librería x86 está en `/data/hydroid/x86/libroblox.so`. El APK en uso es `/data/hydroid/games/roblox-2.749.1427-v2.apks`.
- No pedirle al usuario que abra Roblox si se puede lanzar desde la PC. Si el usuario está jugando (hay botones del control en el log), no cerrar Roblox sin avisar.
- Simbolizar `eboot+N`: el ELF del build (`build-title/llvm-pie.elf`) más `0x1350` (main está en 0x401350). Libroblox: `objdump -d` de la .so x86 (offset = `libroblox+0x…`).

### 3.1 Paso a paso manual (si no hay vigilante)

1. **Compilar** en el WSL del usuario: `cd <repo> && git pull && PS5_OPENGL_PREFIX=/home/ceos/ps5/ps5-opengl-sdk/sdk-1.0.2/ps5-opengl-sdk-1.0.2/sdk bash title/build-title.sh`. Sale `dist/PPSA00000/eboot.bin` (y `/home/ceos/ps5/ps5droid/build-title/llvm-pie.elf`) y su última línea dice `==> PPSA00000 … (eboot.bin N bytes, M imports)`. Las dependencias y rutas están en `BUILD.md`; el build ya está montado en `~/ps5/` de ese WSL.
2. **Respaldar** en la PS5 (ps5upload o FTP): renombrar `/data/homebrew/PPSA26384/eboot.bin` a `eboot.bin.<commit anterior>`, y lo mismo con `imports.txt` y `trace.txt` si existen.
3. **Subir** el `eboot.bin` **y su `imports.txt` nuevo** (`dist/PPSA00000/imports.txt`) a `/data/homebrew/PPSA26384/` (si `imports.txt` queda desfasado, `droid_import_missing()` puede dar falsos positivos). También sirve `PS5=<IP-PS5> bash tools/upload.sh PPSA26384`, que manda solo lo que cambió.
4. **Configurar** `tools.txt` (sección 3) si la prueba lo pide. Guardar una copia del original al lado, por ejemplo `tools.txt.synclog`.
5. **Abrir** Roblox con ps5upload (lanzar `PPSA26384`). Si ya estaba abierto, cerrarlo antes (`games_stop`). El eboot nuevo entra al reabrir.
6. **Esperar** 2–4 min. La ruta de prueba habitual es login → Home → place 17625359962 → teleport a 117398147513099. Si el usuario juega, no cerrar.
7. **Bajar** `android.log` y `trace.txt` a `C:\Users\ceos\Documents\PROYECTOS\roblox-ps5-diag\` con el siguiente número: `android-NN-x86nativeNN.log`. El log se acumula entre arranques: tomar solo el último pid.
8. **Leer** (`grep`): `CRASH`, `STALL`, `RBXCRASH`, `x86: abort`, `kick`/`Disconnect`, `HttpError`, `frames shown for`, `no present for`, `graphics pipeline(s) took`, `futex:`, `x86 prof:`, `onDataModelNotification`, `Joining game`.
9. **Cerrar** Roblox al terminar (salvo que el usuario juegue) y dejar `tools.txt` como estaba.
10. **Volver atrás**: renombrar `eboot.bin.<commit>` a `eboot.bin`. Último build en prueba en PS5: **`32487be`** (respaldos previos en consola: `eboot.bin.dfa473d`, `eboot.bin.3db0a17`).

## 4. Archivos clave del modo x86

| Archivo | Qué hace |
|---|---|
| `src/x86_probe.c` | `x86_native_load()`: lee las opciones de `tools.txt`, pone `droid_x86_game=1`, carga la .so y arranca X86Prof |
| `src/x86_imports.c` | Resolver de imports x86 (`x86_table` primero, luego `wide32`, `linux_abi`, `droid_resolve`). Hilos (`x_pthread_create`: pila de 2 MB, sigaltstack de 1 MB, claves TLS propias), `%fs:0` parcheado, syscalls (`x_syscall` con `sys_map` x86→arm64; 16 instrucciones `syscall` crudas atrapadas con `ud2`+SIGILL), epoll empaquetado, printf `_chk`, crash/stall report, X86Prof |
| `src/arm_imports.c` | Futex: el lado ARM usa buckets; **el x86 usa su propio `xfx_futex`** (cola por bucket, despierta solo al que espera esa palabra). También el informe de futex y el anillo de wakes. JNI x86 (`x86_jni_setup`) |
| `src/vulkan_bridge.c` | Stubs nativos por comando (`native_stub`) y funciones propias en `ours[]`. En x86: vigilante de frames (`x86_frame_watch`), tiempos de esperas, **caché de pipelines** (`pc_*`) |
| `src/gameactivity_host.c` | Ciclo de vida GameActivity; `rbx_client_settings()` (`ClientAppSettings.json` con `FFlagSlowDownRendering=False`, `FLogUserInputProfile=0`, `FFlagEnableSeamlessForceOTAUpdate2=False`); gamepad (`rbx_gp_*`), re-enlace `UserInput` al volver al Home (`rbx_home_rebind_tick`) y háptica DualSense (`HapticProtocol`) |
| `src/android_shim.c` | AAudio sobre `libSceAudioOut` (con `sceAudioOutClose` en `AAudioStream_close`) y ganchos de log de Roblox (`returnToLuaApp`, `onGameLoaded`, `doTeleport`) |
| `src/bionic_shim.c` | libc bionic; `procfile` en memoria para `/proc`; `bionic_sink` para descartar `files/appData/logs/*.log` de Roblox (evita `fflush` de 960 ms/línea); `mc_scope` + `mc_writer` POSIX (incluye `frm.cfg` y `shadercachevk-*.bin`) |
| `src/app_main.c` | Entrada principal, log por `log_fd` POSIX (flush cada 250 ms), DualSense y `droid_pad_rumble_motors(large, small, ms)` |
| `src/java_layer.c` | Objetos/métodos Java simulados, callbacks `com/roblox/ps5/Haptic*Cb` y `android/os/Vibrator` (`VIBRATOR_GAMES`) |
| `src/net_shim.c` | Red. El `connect` no bloqueante se hace en un hilo propio; `poll` reintenta tras un EINTR ajeno |
| `src/linux_abi.c` | `/proc` simulado (`droid_proc_mem` en memoria + caché), `statfs`, `mmap`… |
| `src/wide32.c` | Funciones de `wchar_t` de 32 bits (las de la consola son de 16) |

## 5. Estado actual (al escribir esto)

**Funciona (confirmado en PS5 hasta `pid 165`–`166`, commit `34565c6`):**
- **Home rápido (`35ca8f3` + `dfa473d` + `32487be`):** `APP_READY (Home)` en **1,23 s** (primer cuadro Vulkan en **2,6 s**) con `ClientAppSettings.json` (`FFlagSlowDownRendering=False`, `FLogUserInputProfile=0`, `FFlagEnableSeamlessForceOTAUpdate2=False`).
- **Rivals y Home a 58–60 fps sostenidos:** `280–299/300` cuadros por 5 s en Rivals (`placeId:17625359962`) y `300/300` (60,0 fps) en el Home tras salir.
- **Control y clics al volver al Home (`32487be`, verificado `pid 503`–`504`):** `rbx_home_rebind_tick()` re-enlaza `UserInput`/`Input2` al `LuaApp` DataModel en `onLuaAppDidReturn` cuando expira el DM del juego (`strong < 0`).
- **Sin congelamiento de 38 s en teletransporte 5vs5 ni tirones de `.log` (`32487be`, verificado `pid 504`):** `bionic_sink` descarta `files/appData/logs/*.log`; el 5vs5 de Rivals (`placeId:117398147513099`) pasó de 38,2 s + error 279 a **0,43 s** (`Connection accepted`) y carga completa en **6,5 s**.
- **Sin crash al desmontar partidas (`32487be`):** sonda GPU de `x86_frame_watch` restringida a `X86Diag`.
- **Auto-actualización x86-64 completa en PS5 y hooks dinámicos (`34565c6`, verificado `pid 165`–`166`):** `game_update.c` baja y verifica por firma los 3 APKs (`base`, `arm64_v8a`, `x86_64`) desde `android-runner`; `x86_probe.c` extrae automáticamente `/data/hydroid/x86/libroblox.so` (BLAKE3 bit-a-bit idéntico, `version.txt`); y `rbx_idle_throttle_off()` + `rbx_resolve_user_input()` localizan sus direcciones dinámicamente en RAM sin offsets fijos de `2.749.1427`.
- **Caché SQLite en RAM (`ramdb`, `536221c`, verificado `pid 135`–`139`):** `rbx-storage.db` y `-wal` en RAM con snapshots secuenciales de 1 MB cada 60 s y al cerrar (`Close Game`: **117 ms** para 22 MB, `wal 0 KB` al reabrir). Elimina el congelamiento de **82,3 s** por `pwrite()` en `walWriteToLog` y la demora al recargar assets del Home tras juegos pesados (`107778070777162` → Home en **~20 ms** → `115862955981341` → Home a **60 fps** `300/300`, 0 volcados `trace.txt`).
- **Sin picos de `fopen` ni freezes de Hyperion (`ca730e4` + `dfa473d` + `32487be` + `536221c`):** todo `/proc`, `/sys/*` y `build.prop` en RAM (`256 fopen`: **1,5–1,6 ms**, barrido de Hyperion en **1,6 ms** sin freeze Vulkan) + `IxpSettings.json`, `cache/videos/stats`, `cache/http/RBX*`, `frm.cfg` y `shadercachevk-*.bin` en `mc_scope` con ventana de silencio de 12 s en transiciones.
- **Audio sin fuga de puertos (`ca730e4`)** y **vibración DualSense (`ca730e4`, solo fork)** activos.
- **Caché de pipelines Vulkan persistente** (`cc7862e` + `3db0a17`) y sin kicks por "corrupted files" (`e35f958`).
- **Puente `WebViewProtocol` + `AccountProtocol` (`src/rbx_webview.c`, fork main, verificado `pid 254`..`269`):** cableado real sobre `MessageBus` (`WebView.isAvailable`, `openWindow`, `mutateWindow`, `closeWindow`, `handleWindowClose` + `Account.deviceIntegrityAvailable`/`getIntegrityToken`), doble anidación `params.params` en `Navigation.navigateToFeature`, decodificación Base64 de `challenge-metadata-json`, overlay QR compacto + HTTP `:9026` y limpieza en `gameDidLeave`. Entró a *Robar un Brainrot* (`placeId: 109983668079237`) vía QR móvil + Triángulo sin errores Lua y pasó pruebas automatizadas por Remote Play (regresión `[Rivales]` + ciclo QR/cancelación en `pid 269`).

**Problemas abiertos, por prioridad:**
1. **Retos `403 challengedByGcs` 100% en PS5 sin celular (p. ej. *Roba un Brainrot*):** ya se diagnosticó que es `captchav2` (PerimeterX `PXbf8PROpW`, no Play Integrity) y el puente `WebViewProtocol` entra al juego al resolverlo con QR en celular, **pero el usuario quiere resolverlo directo en la PS5 sin usar teléfono**. En la PS5 (FW 13.20) `libSceWebBrowserDialog.sprx` no existe y el navegador nativo (`sceSystemServiceLaunchWebBrowser`, botón Cuadrado) fue rechazado en bucle por PerimeterX. Próxima evaluación: probar `rikleigh/parallax-browser` (`PPSA99207`, WPE WebKit moderno con JIT/GPU sobre RADV) para ver si pasa PerimeterX antes de decidir integrarlo.
2. **Atasco intermitente al arrancar** (pasa en ~1 de cada 2–3 arranques; reabrir lo esquiva).
   - Login y Home bien (APP_READY ~2 s). Después de `[_UniversalAppPatch] … Stop otaPollingTimer` (~17 s), la app de Lua no avanza a `APP_READY(ExperienceDetail)` y el juego dibuja 0 frames.
   - El hilo que presenta duerme en `libroblox+0x2c38a26` (futex `WAIT_BITSET|PRIVATE`, op 137) sobre una palabra que solo sube 1 vez por segundo, despertado por un único worker (`…4f6c0`) a ritmo de reloj.
   - Aún no se sabe qué espera la parte Lua. Ideas: comparar el orden de trabajos y llamadas JNI entre una corrida buena y una mala; revisar timers de futex con plazo absoluto; mirar el parche OTA (`DataModelPatch`).
3. **Teclado y chat**: `sceImeDialog` no tiene código en esta consola (5 funciones vacías). Escribir en el chat o el login probablemente falla.
4. **Partidas largas** (15–30 min): vigilar consumo de memoria (llegó a 1,1 GB "lazy memory" y a 3,78 GB de proceso en `pid 126`) y estabilidad tras varios cambios de juego seguidos.
5. **Música/audio residual**: confirmar tras `ca730e4` si todos los juegos ya dan música y efectos completos o si en algún título específico queda un problema de streaming FMOD distinto a la fuga de puertos `sceAudioOut`.
6. Personajes "sin cargar": eran assets **moderados por Roblox** (`wasModerated: true`), no un fallo nuestro. Si el usuario los ve con texturas negras o rotas, pedir foto.

## 6. Herramientas de diagnóstico que ya existen

- **CRASH** en `trace.txt`: rip, frames y, con trace, los últimos imports del hilo.
- **STALL** (SIGXCPU) en `trace.txt`: al primer "no present" y 30 s después del primer frame, cada hilo x86 con su rip, frames y `futex place N, last op M, node …: word … slept on … (now …), woken …` (0 fuera, 1 lock, 2 dormido, 3 despertando).
- **Vigilante de frames** (`vulkan_bridge.c`): mientras no hay presents registra `vulkan: no present for N ms; last Vulkan command`, la prueba de GPU, `vulkan: the thread presenting frames is …` y el informe de futex cada 5 s:
  - `futex: in N s thread … on … : waits, came back at once, wakes` (los 16 más activos);
  - `futex: thread … (presenting frames) asleep … on … (word, slept on)` seguido de `futex:   woken … ago on … by thread …`;
  - `futex: N x86 waits asleep now (M lost)`.
- **Histograma** cada 5 s: `vulkan: frames shown for 1 refresh A, 2 refreshes B…` (300 = 60 fps).
- **X86Prof** (`tools.txt`): SIGPROF por turnos cada 250 µs a los hilos x86. En ventanas de menos de 250 frames registra `x86 prof:` con los sitios más ocupados y dónde duerme el hilo que presenta. Ya no rompe la red (`e597059`).
- `vulkan: slow …` (esperas de 30 ms o más), `vulkan: N graphics pipeline(s) took N ms`, `x86: thread N … -> rc (N made)`, `x86: raw syscall …`.

## 7. Historial de arreglos x86 (pruebas en la PS5)

En orden (los detalles están en CAMBIOS-FORK.md):

- printf `_chk`: `4a590bd`.
- JNI con placeholder 0x42424242: `3527303`.
- Claves TLS propias: `a8d087b`.
- Atributos de hilo propios: `047f12f`.
- `%fs:0` = 0 en la PS5 (mimalloc) y mmap de 1,2 GB: `74e90ae`.
- Allocator de Vulkan en NULL: `4b97413`.
- abort/exit con nombre: `9a900ab`.
- 16 syscalls crudas atrapadas (futex y una comprobación ofuscada): `c1222ce`.
- Pilas de señales de 1 MB: `2e79b1e`.
- 64 KB de pila en `ib2_sixty` (cada fopen): `b2f1baa`.
- `wchar_t` de 32 bits (abort al abrir el audio): `13ee898`.
- Pilas de hilo de 2 MB y errno Linux de pthread (EDEADLK falso): `1b2c5a8`.
- `statfs`/`fstatfs` crudos (kick "corrupted files"): `e35f958`.
- Futex x86 propio: `cdb8905`.
- EINTR en connect/poll y lista de hilos: `e597059`.
- Caché de pipelines: `f3c5990` → `9892352`.
- Close Game con aviso: `2cee127`.
- Caché de pipelines del juego fusionada + vigilante menos intrusivo (≥3 s): `cc7862e`.
- Caché de pipelines en `data_path` (evita que `move_data_out` la mueva al reabrir): `3db0a17`.
- Arranque rápido del Home (`FFlagSlowDownRendering=False` + caché local de `client_settings.json`): `35ca8f3`.
- Mando al volver al Home (no desconectar en modo cursor + suprimir resync espurio en `returnToLuaApp` + resync en dos pasos): `0ee8067`.
- Sonido en segundas partidas (`sceAudioOutClose` en `AAudioStream_close`), `/proc` en memoria + `mc_writer`/`log_fd` POSIX contra tirones de `fopen`, y vibración DualSense en Roblox (`HapticProtocol` + `nativeUpdateMobileHapticsState`, solo fork): `ca730e4`.
- Override `ClientAppSettings.json` (Home en 1,35 s), `UpdateSurfaceApp` al volver al Home (60 fps sin caída a 5 fps), `/proc/self/oom_score` en memoria (`256 fopen`: 4,4–10,5 ms) y limpieza de `RbxInputTrace`: `dfa473d`.
- Re-enlace de `UserInput` al volver al Home (mando + clics), sonda GPU `x86_frame_watch` solo en `X86Diag`, `bionic_sink` para `.log` de Roblox (5vs5 en 0,43 s sin error 279) y 2.º juego sin destruir `RenderView` (`FFlagEnableSeamlessForceOTAUpdate2=False` + `frm.cfg`/`shadercachevk` en `mc_scope`): `32487be`.
- Caché SQLite en RAM (`ramdb` para `rbx-storage.db`/`-wal`, elimina freeze de 82,3 s y recarga lenta del Home), todo `/proc` y `/sys` en RAM (`256 fopen`: 1,5–1,6 ms), `IxpSettings.json`/`videos/stats`/`http/RBX*` en `mc_scope`, ventana de silencio 12 s y `rbx_idle_throttle_off()`: `536221c`.
- Auto-descarga y extracción automática de `config.x86_64` (`libroblox.so`) + resolución dinámica en RAM de `RenderingThrottleDelayInMS` y `UserInput`/`Input2` sin offsets fijos (verificado `pid 165`–`166`): `34565c6`.

## 8. Cómo documentar

Seguir `docs/PAUTA-DOCUMENTACION.md` (dónde, con qué formato y qué decirle al usuario).

## 9. Siguientes pasos sugeridos

1. Subir el binario recompilado con la corrección menor de unidad `fs_now()` y guardado temprano en `Close Game` (`536221c`) y verificar que el flush en segundo plano baja de ~2,2 s a ~150 ms.
2. Atasco intermitente del arranque: buscar qué espera la parte Lua (ver sección 5, punto 2).
3. Teclado (`sceImeDialog`) y estabilidad en partidas largas (15–30 min, varios cambios de juego).
4. Opcional: evaluar esperas nativas del kernel (`_umtx_op`) en lugar del futex con mutex/cond si siguen apareciendo caídas de CPU/futex en juegos muy pesados.

### Actualización 2026-12-15 — Integración `d8ee944`, `2.750.2046` (25104), auto-arquitectura y PR #4
- Auto-actualización real probada en PS5 de `2.749.1427` (`24086`) → `2.750.2046` (`25104`): descargó los 3 splits,
  verificó firmas, extrajo `libroblox.so` (132 MB) y resolvió dinámicamente todos los offsets nuevos (`dm_off` cambió
  de `0x1370` a `0x1450`, `RenderingThrottleDelayInMS` a `+0x73d4e18`) sin tocar código.
- `rbx_idle_throttle_off()` ahora re-clampa automáticamente tras el reload de `DynamicFastVariableReloader` (~120 s).
- `X86Native` ahora es automático (imports directos por defecto) con fallback limpio a ARM64 (`NoX86Native`/`ForceArm64`).
- Documentado en `README.md` y enviado en https://github.com/OdobGames/roblox-ps5/pull/4.

### Actualización 2026-12-15 (fork main) — Puente `WebViewProtocol` (`403 challengedByGcs`) y análisis 100% en PS5
- **Resuelto en local:** cableado de `WebViewProtocol` + `AccountProtocol` en `MessageBus`, esquema exacto `params.params` de `RobloxHybrid` (elimina error Lua `attempt to index nil with 'urlPath'`), Base64 `challenge-metadata-json`, QR compacto esquina superior derecha + redirección `:9026`, limpieza automática en `gameDidLeave` y sincronía obligatoria de `imports.txt` (`sceSystemServiceLaunchWebBrowser` resuelto).
- **Pruebas verificadas:** 8/8 suites ASan+UBSan en host; entrada real a *Robar un Brainrot* (`109983668079237`) vía QR móvil + Triángulo; regresión `[Rivales]` (`17625359962`) y ciclo completo QR/cancelación en *Robar un Brainrot* por Remote Play en la PS5 de pruebas (`pid 269`).
- **Siguiente prioridad #1 (petición explícita del usuario — sin usar celular):** probar en la PS5 `rikleigh/parallax-browser` (`PPSA99207`, WPE WebKit moderno con JIT y GPU RADV) frente al captcha `PXbf8PROpW` de *Robar un Brainrot* (y opcionalmente re-probar el botón **Cuadrado** ahora que `sceSystemServiceLaunchWebBrowser` ya resuelve). Si `Parallax Browser` lo pasa con DualSense/touchpad, evaluar su integración en `roblox-ps5`.
