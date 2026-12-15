# Cambios de este fork (Donas4Ceos/roblox-ps5)

Sobre la versión 01.001.000 del proyecto original. Cada cambio va en su propio commit en la rama
`claude/project-thread-ofm1cy`; el commit "Fork only" (el `update.txt` con el espejo) se deja fuera
de un PR al proyecto original.

## Por qué no arrancaba (2026-12-11)

Roblox ya no se publica como un APK completo: viene partido en una **base** (sin librerías, con las
assets) y un **split por CPU** (`config.arm64_v8a`, con las librerías). Hydroid solo juntaba las
partes si venían dentro de un paquete (`.xapk`, `.apks`, `.apkm`). Con los `.apk` sueltos en
`/data/hydroid/games/`, cada uno se tomaba como un juego distinto:

- la base sola: `Android: no game entry point in the APK libraries`;
- el `config.arm64_v8a` solo: Roblox arranca y aborta a los 3,5 s
  (`boost::filesystem::canonical: ... app_assets/android`), porque las assets están en la base.

Sin cambiar código basta un `.apks` (un zip con `base.apk` y `split_config.arm64_v8a.apk`), hecho
con `tools/make_apks.py`: las entradas tienen que ir **sin comprimir (stored)** y con un
`manifest.json` que diga el paquete. Un `.apks` con las entradas comprimidas (lo que hacen por
defecto .NET o 7-Zip) pierde el paquete: la app corre con el nombre del archivo y los ajustes de
Roblox (la caché de traducción compartida, el WarmStart) quedan apagados: 40-48 cachés, 199 s de
traducción en 11 minutos, ~10 fps (2026-12-11). `f58bacb` corrige el paquete al arrancar.

```bash
python3 tools/make_apks.py com.roblox.client-24086.apk com.roblox.client-config.arm64_v8a-24086.apk -o roblox-24086.apks
```

## Cambios

| Cambio | Archivos | Pruebas |
|---|---|---|
| Los splits sueltos junto a su base se cargan como splits (mismo paquete y versión; otras CPU e idiomas fuera). Un split suelto ya no aparece como juego. | `src/game_file.c`, `src/app_main.c` | `tests/test_game_file.c` |
| UDP: el contador de sockets por dirección era `unsigned char` con límite 320: a los 256 volvía a 0. | `src/net_shim.c` | — |
| Descarga del último release del juego antes de arrancar, opcional (ver abajo). | `src/game_update.c` | `tests/test_game_update.c` |
| Verificación completa de firmas APK v2 / v3 / v3.1, como la hace Android al instalar. | `src/apk_verify.c` | `tests/test_apk_verify.c` |
| El idioma de la consola para el juego (antes siempre inglés). | `src/droid_locale.c` y las respuestas de idioma | `tests/test_droid_locale.c` |
| Menú rápido en la app de un solo juego (Options 1,5 s) con la fila "Game updates". | `src/quick_menu.c`, `src/app_main.c` | — (solo en consola) |

## Actualización automática

Se activa solo si hay un `update.txt`:

1. `/data/hydroid/update.txt` en la consola (sobrevive a las actualizaciones de la app), si no
2. `/app0/update.txt`, el que trae la app (`tools/make_release.sh` copia el `update.txt` de la raíz
   del repo si existe; en el proyecto original no existe).

```
github Roblox-DeployHistory-Updates/android-runner
cert <sha256 de un certificado, 64 hex>   (opcional; si no hay, los de Roblox que trae el código)
off                                       (apaga la descarga sin borrar lo demás)
```

Al arrancar consulta `https://api.github.com/repos/<owner>/<repo>/releases/latest` (el tag es el
versionCode). Si es más nuevo que lo instalado, baja la base y los splits que hacen falta
(`arm64_v8a`, densidades, inglés) a `/data/hydroid/games/.update/` con reanudación, y revisa cada
APK antes de usarlo:

- la firma v2/v3/v3.1 verificada criptográficamente (firma del firmante, digest del contenido en
  bloques de 1 MB, el certificado con la misma clave);
- el certificado es uno de confianza: Roblox v2/v3 `44932ea35a17a267372d71b54d1a0cb3da0dca5113e94406ae2fe18090ba1477`,
  Roblox v3.1 (clave rotada) `2bebd189e8d3106401347056c93d045b61e20e22d0c3cbed85474aeb00a3d12a`;
- paquete, versión y base/split como dice el release.

Si algo falla (sin red, firma mala, otro paquete), el juego se queda como estaba. Si todo está bien,
la versión anterior pasa a `/data/hydroid/games/old/` (la que había ahí antes se borra) y la nueva
queda en `/data/hydroid/games/`.

El espejo `Roblox-DeployHistory-Updates/android-runner` no es de Roblox: copia cada hora los archivos
de Google Play. Por eso la firma se revisa siempre, venga de donde venga.

En el menú rápido, "Game updates" cambia entre On y Off (escribe `/data/hydroid/update.txt`); ✕ pide
el repositorio con el teclado de la consola (en una consola sin teclado del sistema, dice dónde
escribirlo).

## Idioma

Al arrancar se lee el idioma del sistema de la PS5 (`sceSystemServiceParamGetInt`, parámetro 1) y se
convierte a Android (`20` → `es-419`, `3` → `es-ES`, `17` → `pt-BR`, ...). Para forzar otro: una línea
como `es-419` en `/data/hydroid/language.txt`. Roblox recibe su propio nombre (`es_es` para todo el
español, `pt_br` para el portugués; un idioma que Roblox no tiene queda en `en_us`). El log dice
`locale: ...` con el resultado.

Pendiente de confirmar en la consola: que el número que da la PS5 para español de Latinoamérica es
el 20, y si Roblox prefiere el idioma de la cuenta una vez iniciada la sesión.

## Control que deja de responder

Antes, el homebrew abría el control una sola vez y avisaba a Roblox del mando una sola vez. Si el
control se desconectaba (batería, Bluetooth, apagado y encendido) o Roblox rehacía su entrada al
cambiar de servidor (teletransporte o "The server has shut down"), el juego se quedaba sin control.

- `src/app_main.c` (`pad_read`): anota en el log `pad: controller disconnected` / `back`; si las
  lecturas fallan más de 1 s o el control sigue ausente 3 s, cierra y vuelve a abrir el control
  (`pad: ... reopening the controller`).
- `src/gameactivity_host.c` (`rbx_gp_resync`): cuando el log de Roblox dice `doTeleport`,
  `Teleported` o `Client:Disconnect`, o el control volvió, se le vuelve a anunciar el mando a Roblox
  (desconectar y conectar) con la primera pulsación pasados 1,5 s. El log dice
  `roblox: gamepad announced again (...)`.
- El log de botones ya no se corta a los 24: después anota uno de cada 200, con su número.

Sin probar en la consola todavía (hace falta compilar). Mientras tanto, mantener presionado el clic
del touchpad 0,6 s cambia entre mando y cursor, y eso también vuelve a anunciar el mando.

## Memoria que no se devolvía (cierre por memoria tras varios cambios de servidor)

Log del 2026-12-11: después de 3 teletransportes, `mmap: no way to reserve 24 KB; trying real memory`
se repetía, y a los 10 minutos Roblox se cerró con `RBXCRASH: OutOfMemoryGraphics`.

Causa (`src/linux_abi.c`): las reservas de espacio sin memoria (`mmap` con `PROT_NONE`, como las de
mimalloc) se guardan en una tabla de 256 que solo se liberaba si el juego hacía `munmap` de la
reserva entera y con el tamaño redondeado a 2 MB. Una reserva de 24 KB liberada con 24 KB, o un
asignador que recorta su reserva o libera un segmento de en medio, la dejaba ahí para siempre, con
su memoria. La tabla se llenaba y desde ahí cada reserva se tomaba como memoria real.

Arreglo:
- Se guarda el tamaño que pidió el juego (`asked`); un `munmap` desde el inicio con ese tamaño
  libera la reserva.
- `vres_unmap_part`: un `munmap` de una parte marca sus trozos de 64 KB como liberados; un trozo de
  2 MB liberado entero devuelve su memoria a la consola (y sigue reservado); la reserva liberada
  entera se suelta. Un `mmap` fijo encima vuelve a marcarla en uso.
- La tabla pasa de 256 a 1024, y el log dice cuándo se llena y cuántas hay abiertas.

## Lag en partidas con muchos jugadores: qsort como código ARM

ArmProf en una 5 vs 5 (2026-12-11): cinco hilos de Roblox pasaban ~60 % de su tiempo en `qsort`
(unos 3 núcleos). El `qsort` era el de la consola, y cada comparación saltaba del código nativo al
ARM emulado de Roblox y volvía: ese salto, no ordenar, era lo caro.

Ahora, en Roblox, `qsort` y `bsearch` corren como código ARM dentro del juego
(`tools/guest/sort.c`, un introsort sin llamadas ni datos externos), así que cada comparación es
una llamada ARM normal. `tools/guest/build.sh` lo compila con clang para aarch64 y genera
`src/guest_sort_code.h` (no hace falta para compilar Hydroid, el .h ya está en el repo).
`tests/test_guest_sort.c` lo compara con el `qsort` de libc. Para volver al de la consola:
`HostQsort` en tools.txt. El log dice `arm: qsort / bsearch run as ARM code`.

## Prueba de concepto: Roblox x86_64 nativo (X86Probe)

El CPU de la PS5 es x86-64. Roblox publica también su librería para Android x86_64
(`com.roblox.client-config.x86_64-<versión>.apk`, en el mismo release del espejo). Corriéndola
nativa no haría falta traducir ARM. `src/x86_probe.c` es la primera prueba:

1. Sacar `lib/x86_64/libroblox.so` del split x86_64 y subirlo a la PS5 como
   `/data/hydroid/x86/libroblox.so`.
2. En el `tools.txt` de Roblox (`/data/homebrew/PPSA26384/data/games/com.roblox.client/tools.txt`):
   - `X86Probe` (solo lee el archivo: anota sus librerías y sus llamadas directas al kernel; el
     juego ARM arranca como siempre), o
   - `X86Probe run` (además lo carga con el mismo cargador, corre sus constructores y su
     `JNI_OnLoad` nativos y se detiene: el juego ARM no arranca). Con `SyncLog` en otra línea, el
     log se escribe al instante por si se cierra.
   - Otra ruta: `X86Probe /otra/ruta/libroblox.so run`.
3. En `android.log`, las líneas `X86Probe:` dicen qué imports faltan, dónde llama al kernel
   (números de Linux) y si `JNI_OnLoad` volvió.

Primera prueba en la consola (2026-12-11): la librería cargó y se reubicó, solo llama directo al
kernel para `gettid` y `getpid`, pero le faltaban 250 funciones y se cerró en sus constructores.

Etapa 1 (`src/x86_imports.c`, usado solo por X86Probe):
- Resolver propio: primero lo que cambia entre arm64 y x86-64 (struct stat, struct epoll_event
  empaquetada, los números de `syscall()`, callbacks nativos como `pthread_create` o `qsort`, va_list
  del host para `vsnprintf` y compañía, `setjmp`/`longjmp` con el jmp_buf de bionic x86-64, señales
  respondidas sin entregar), luego las tablas de `droid_resolve` y luego las de `linux_abi.c`.
- Las instrucciones `syscall` propias de la librería (gettid, getpid) se cambian al cargarla por
  llamadas a un stub puesto justo después de la librería (`so_x86_fixup` en `soloader.c`).
- Cada import que siga faltando dice su nombre en el log cuando se llama (`X86Probe: CALLED ...`).
- `tests/test_x86_imports.c` prueba setjmp/longjmp, el parche de las llamadas al kernel y la
  conversión de struct stat en la PC.

Diagnóstico de cierres (etapa 4): cada función que importa la librería x86 pasa por un stub que
anota la llamada en un anillo de 32. Si hay un CRASH, `trace.txt` (junto a `android.log`) lleva
líneas `CRASH x86 import call N: nombre` (las últimas llamadas, de cualquier hilo),
`CRASH x86 rip ... = función+offset` (la función importada más cercana por debajo) y
`CRASH x86 sp[i] libroblox+offset` (los retornos de la librería en la pila).

Etapa 5 (7034846): en la consola la librería carga (`so_load = 0`), todos sus constructores corren
nativos y `JNI_OnLoad` devuelve `0x10006` sin cierres. Faltan 14 funciones multimedia (AImage*,
AImageReader*, AHardwareBuffer, AMediaCodec create*, AMediaFormat getBuffer/setFloat/toString).

### Etapa 6: X86Native, el juego real con la librería x86_64

Opción de `tools.txt` (`/data/homebrew/PPSA26384/data/games/com.roblox.client/tools.txt`):

```
X86Native
SyncLog
```

(Sin la línea `X86Probe`: si sigue ahí, la prueba de carga corre primero y se detiene.) Sin la
línea X86Native, todo sigue como siempre (librería ARM por el traductor). Con ella, `app_main.c` no
carga ninguna librería ARM: `x86_native_load()` (`src/x86_probe.c`) carga
`/data/hydroid/x86/libroblox.so` con el resolver x86 y entrega el módulo al mismo host de
GameActivity que usa la versión ARM (`gameactivity_run`). Para eso, con `droid_x86_game` puesto:

- `arm_call`, `arm_call_full` y `arm_call_jni` (`arm_cpu.cpp`) llaman nativo con
  `x86_native_call` (`x86_imports.c`): los primeros 6 enteros en registros, el resto y los de pila en
  la pila, los float en xmm0-7. Así funcionan sin cambios el toque, `nativePassInput` y
  `nativePassCurrentDisplayRefreshRate`.
- `arm_callback` y `arm_callback_guest` devuelven el mismo puntero (ya es código nativo).
- `arm_jni_env()` / `arm_java_vm()` devuelven el JNIEnv y JavaVM x86 (las mismas funciones que
  la ruta ARM, sin thunks); los callbacks de la capa Java y el host de GameActivity usan esos.
- Vulkan: `dlsym(libvulkan.so, "vk...")` pasa por el puente (`vk_bridge_dlsym`), que en este modo
  entrega las funciones del host directamente, sin thunks ARM y sin anular el allocator.

Primera prueba (44a3caf, 2026-12-11): cargó, `JNI_OnLoad = 0x10006`, restauró la sesión y corrió
NativeSettingsInterface; luego se cerró dentro de Hydroid porque `__vsnprintf_chk` venía de
`linux_abi.c`, que lee un va_list de AArch64. Ahora `x86_table` tiene versiones nativas de
`__vsnprintf_chk`, `__vsprintf_chk`, `__snprintf_chk`, `__sprintf_chk`, `printf` y `vprintf`, y el test
comprueba que todas las funciones con va_list o `...` que importa Roblox salen de esa tabla (las
demás que usa, como `fprintf`, `syslog` o `__android_log_print`, ya son C variádico del host).

Segunda prueba (4a590bd): pasó el printf y llegó a `nativeSetAssetPath` y
`nativeEnableVersionBFlagCache`; se cerró en 0x42424242 tras `Unknown field name "osVersion"`.
FalsoJNI responde lo desconocido con ese relleno y luego lo lee; la ruta ARM no lo ve porque sus
funciones JNI (`arm_imports.c`) lo filtran. Ahora el código x86 recibe la misma tabla
(`x86_jni_setup`: las funciones de la ARM sin thunks, y las `...V` con el va_list del host), un
JNIEnv por hilo como en ARM, y su propio JavaVM (`AttachCurrentThread`/`GetEnv`/`GetJavaVM`).

Tercera prueba (3527303): pasó el JNI, `RbxStorage::init`, arrancaron sus hilos y llegó a
`gameActivity_onFlagsLoaded`; luego 8 hilos se cayeron en la consola (libkernel+0x41aeb, dirección
0x70). Para no adivinar, el diagnóstico ahora da más: el anillo (256) guarda de qué hilo es cada
llamada y el CRASH lista las del hilo que falló (`CRASH x86 mine`), la cadena de marcos por rbp
(`CRASH x86 frame N: libroblox+...`), y el log dice dónde empieza cada hilo que crea la librería
(`x86: thread N: start libroblox+...`).

Cuarta prueba (ebdf481): llegó a la red real (getaddrinfo y connect a los servidores de Roblox).
El diagnóstico por hilo mostró la causa de los 8 cierres: cada hilo nuevo de la librería se caía en
su primer `pthread_setspecific`, que iba directo al de la consola. Ahora las claves de hilo de la
librería x86 son propias, como en la ruta ARM: 256 claves, valores en TLS de Hydroid, y los
destructores corren al terminar el hilo (`x_thread_entry`) o en `pthread_exit`.

Quinta prueba (a8d087b): las claves propias funcionaron y el arranque llegó a DataModelPatch y al
"Hello World" del FLog; luego 5 hilos se cayeron a la vez dentro del allocator de Roblox con
punteros basura, y el anillo vio a todos como "thread 0" (su `%fs:0` en 0). El allocator usa
`%fs:0` como id de hilo; si vale lo mismo en todos los hilos, comparten su heap. Los hilos se
creaban con el atributo de pthread del juego tal cual (su pila puesta por `linux_abi.c`). Ahora,
como `arm_pthread_create`, se crean con un atributo propio del host (8 MB de pila o lo que pida el
juego si es más, y el mismo detached/joinable). El log dice por hilo `x86: thread in: pthread ...,
fs:0 ..., its keys at ...` para comprobar que cada uno tiene su TLS.

Sexta prueba (047f12f): cada hilo tiene su TLS (las claves en direcciones distintas) y ya no hubo
cierres en grupo; pasó DataModelPatch. Pero el log mostró `fs:0 0` en todos los hilos: bionic
x86-64 deja en `%fs:0` un puntero a sí mismo y el allocator de Roblox (mimalloc) lo usa como id de
hilo, en 7 instrucciones (`mov`/`cmp`/`xor` con `%fs:0x0`). Con 0 en todos, para el allocator todos
los hilos son el mismo y comparten un heap sin locks. Al cargar, `fs0_fix` cambia cada una por una
llamada a un stub propio que guarda todos los registros y las flags, toma `pthread_self()` y hace
la misma operación (su registro, sus flags); el test lo prueba con las tres formas. Además, con
X86Native un mmap de archivo compartido y escribible de 256 MB o más (memProfStorage.json pidió
1.2 GB) se rechaza con ENOMEM: aquí solo podría ser una copia que nunca se escribe al archivo, y
Roblox sigue sin él.

Séptima prueba (74e90ae): **primera vez con la sesión iniciada en x86 nativo**. Vulkan creó la
pantalla 1920x1080 y la swapchain, cargó 2919 shaders, `userDidLogin`, arrancó LuaApp y empezó a
cargar el menú. A los ~5 s la consola cerró el proceso sin señal (sin CRASH) y se reiniciaron la
interfaz del sistema y ps5upload: apunta a la GPU o el compositor. Diferencia con la ruta ARM: ahí
los thunks de Vulkan pasan NULL como `VkAllocationCallbacks`; en X86Native se pasaba el allocator
de Roblox al driver. Ahora cada comando con allocator pasa por un stub nativo que lo pone en NULL
(`native_null_alloc`), igual que ARM. `vkQueueSubmit` deja en el log las 3 primeras llamadas en
X86Native y cualquier resultado que no sea VK_SUCCESS (DEVICE LOST incluido).

Octava prueba (4b97413): mismo final a los ~3,6 s, otra vez reinicio de la interfaz del sistema y
ninguna línea `vulkan: submit` (muere antes del primer envío a la GPU). No es memoria (336 MB de
memoria perezosa como máximo, 11.7 GB de memoria directa libres). Para ver el paso exacto, en
X86Native cada comando de Vulkan pasa por un stub propio (`native_stub`) que, además de anular el
allocator, deja en el log `vulkan: first call of vkXxx` la primera vez que se llama (con SyncLog
cada línea se escribe al momento): el último nombre es el que estaba en curso. Y cada hilo x86
tiene su propia pila de señales (`sigaltstack`), para que un desbordamiento de pila llegue al
manejador de CRASH en vez de cerrar en silencio.

Novena prueba (f9f992d): **primer frame en pantalla** en x86 nativo (5.2 s), con toda la cadena
de Vulkan (pipelines, dibujo, copias, acquire, submit, present). Se cerró ~0.1 s después sin
CRASH, mientras el menú cargaba el avatar, y otra vez con reinicio de la interfaz del sistema.
Ahora: `abort`, `exit`, `_exit`, `_Exit`, `raise`, `pthread_kill` y `kill` de la librería x86 son
nativos y dejan en el log quién los llamó (`libroblox+offset`) antes de terminar; antes `raise` y
`pthread_kill` iban a la emulación de señales de ARM. Y en X86Native el log tiene los primeros 60
`vkQueueSubmit` y los primeros 40 `vkQueuePresentKHR` con su resultado (DEVICE LOST incluido).

Décima prueba (9a900ab): ninguna salida voluntaria (ni abort, ni exit, ni raise). submit 1-3 y
present 1 dan 0 y luego ya no hay submit 4 ni present 2; los demás hilos siguen ~0.5 s y el proceso
desaparece sin señal (la interfaz del sistema esta vez no se reinició). El arranque de Vulkan es
idéntico al de la ruta ARM. Ahora, en X86Native:
- el hilo que presenta los frames ya no se mueve a un núcleo propio con prioridad máxima (en ARM
  sí): código nativo que espera girando con esa prioridad puede dejar sin CPU a los demás;
- un vigilante (`x86_frame_watch`) que, si pasan 300 ms sin present, dice cuál fue el último
  comando de Vulkan llamado y prueba la GPU con una fence propia (responde, colgada o DEVICE LOST).

Prueba 11 (f78183d): el vigilante respondió "the GPU runs, the game waits on something": la GPU
no está colgada; el hilo de render terminó el present 1 y se quedó esperando. Ahora, cuando el
vigilante dispara por primera vez, cada hilo x86 (los de `x_pthread_create` y el que cargó la
librería) recibe SIGXCPU y escribe en `trace.txt` dónde está: líneas `STALL x86 thread ... rip` y
`frame N: libroblox+...`. En X86Native además se registran el looper (addFd, poll, prepare) y el
resumen del Choreographer (callbacks pedidos / ejecutados) cada segundo.

Prueba 12 (4e635ea): el volcado STALL dio la causa raíz. El hilo de render esperaba en el futex
emulado (vía `syscall()`), pero libroblox tiene además 16 instrucciones `syscall` propias que no
seguían el patrón `mov $n, %eax; syscall` (su futex wait/wake con instrucciones entre medio, y un
chequeo ofuscado con números calculados: openat, read, close...). Iban directo al kernel de la
consola, donde los números de Linux son otras llamadas (202 = __sysctl; 0 = syscall indirecta,
así que read(1) = exit(1)): el wake nunca llegaba al futex emulado, y las muertes en seco de las
pruebas 7 a 11 salen de ahí. Ahora esas 16 (lista sacada con objdump de la 2.749.1427 x86_64, cada
una comprobada: `0f 05` en su sitio) se cambian por `ud2`; el SIGILL en esas direcciones toma rax
como número x86-64 y rdi/rsi/rdx/r10/r8/r9 como argumentos, lo sirve como las llamadas crudas de la
ruta ARM (`arm_linux_syscall`, -errno en rax) y sigue después. Las primeras 64 (menos futex) quedan
en el log como `x86: raw syscall N at libroblox+...`. Otra build de la librería: el log dice 0.

Prueba 13 (c1222ce): las trampas se instalaron (11 de 16; las otras 5 ya eran gettid/getpid) y
la espera del hilo de render resultó normal (un futex de su sistema de tareas). Pero en la prueba
anterior ya había tres CRASH con la dirección justo debajo de un bloque de 64 KB y el rip dentro del
propio Hydroid: el manejador de señales (que también sirve la memoria perezosa, leyendo trozos de
archivo) se desbordaba en su pila alternativa de 64 KB, y un fallo así termina en un cierre del
kernel sin ninguna línea. Ahora la pila alternativa es de 1 MB: la del hilo principal
(`crash_setup`) y una por cada hilo que corre código de la librería (`x86_altstack_here`: los de
`x_pthread_create`, los del host que entran por JNI, `x86_native_call` o el looper).

Argumentos opcionales: `X86Native notrace` quita el anillo de imports (más rápido, pero un CRASH ya
no dice qué import se llamó al final); `X86Native /otra/ruta/libroblox.so` usa otro archivo.

Qué mirar en la prueba (es el juego real, no se cierra solo; la prueba automática lo deja correr
unos 3 minutos y lo cierra): en `android.log` `X86Native: so_load = 0`, `gameactivity: JNI_OnLoad`,
`roblox: nativeGameGlobalInit done`, `vulkan: first frame presented`, los `fps` del juego y cualquier
`X86Probe: CALLED missing import`; si se cierra, las líneas `CRASH x86` de `trace.txt`. Al terminar
hay que quitar `X86Native` de `tools.txt` para volver a la versión ARM.

## Pruebas

```bash
sh tests/run.sh
```

En Linux con gcc o clang, zlib y Python con `cryptography`. Compila mbedTLS para la PC la primera vez.
Todo corre con AddressSanitizer y UndefinedBehaviorSanitizer. Los APK de prueba se generan y se
firman ahí mismo con llaves desechables; no se usa ningún archivo de Roblox. GitHub Actions corre lo
mismo en cada push (`.github/workflows/host-tests.yml`), junto con `tools/check-fixes.sh`.

La verificación de firmas también se probó con un APK real de GitHub (NewPipe 0.27.6: certificado
`cb84069b...5cab`, el publicado) y con ese mismo APK con un byte cambiado (rechazado).

Lo que solo se puede probar en la consola, compilando Hydroid (`title/build-title.sh`, que necesita
el toolchain de PS5_Vulkan): la descarga real, el menú rápido y el idioma.

### Prueba 14 (2e79b1e) y arreglo: 64 KB de pila en cada fopen/open

- Con las pilas de señales de 1 MB ya se ve la causa del cierre silencioso de las pruebas 12–18: `CRASH signal 11` en tres workers (A, C, F), siempre en la misma dirección (`…fe298`), con rip en `ib2_sixty` (linux_abi.c).
- `ib2_sixty` (el ajuste de 60 fps de Infinity Blade II) corre en cada `fopen`/`open` de cualquier juego y tenía `char buf[65536]` en la pila. El prólogo sondea los 64 KB antes de mirar si el juego es IB2. Los workers de Roblox x86 hacen sus trabajos con poca pila, así que el sondeo cae en la página de guarda justo cuando la interfaz empieza a abrir archivos tras el primer frame.
- Arreglo: el buffer de `ib2_sixty` y el de `copy_file` pasan al heap. La compilación del eboot lleva `-Wframe-larger-than=16384`, así que el log de compilación nombra cualquier otra función con un frame grande.

### Prueba 15 (b2f1baa): 89 s de vida y el Home cargado; arreglo de los caracteres anchos

- Gran avance: frames reales (ratos a 60), y a los 84–89 s el log muestra la interfaz del Home y `APP_READY … ExperienceDetail`. El juego se cerró 10 ms después de abrir la salida de audio de FMOD, con un abort del host.
- La cadena x86 del abort pasa por libroblox+0x5d7c857, justo después de un `wmemchr` y un `memmove` dentro de un `std::wstring`. En modo x86 las funciones anchas (`wmemchr`, `wcslen`, `mbrtowc`…) venían de la libc de la consola, que usa `wchar_t` de 16 bits; Android usa 32 bits. El lado ARM ya usa `wide32.c` para eso, pero `x86_import` no lo consultaba.
- Arreglo: `x86_import` pide primero a `wide32_resolve`. `wide32.c` gana `mbsnrtowcs` de 32 bits, que la libc++ de la x86 usa y que antes venía de `linux_abi.c` con el `wchar_t` de la consola. Test nuevo: `wmemchr` sale de wide32.
- Diagnóstico de la espera de ~1 minuto antes del Home: a los 30 s del primer frame se escribe en trace.txt dónde está cada hilo x86 (`STALL --- 30 s …`).

### Prueba 16 (13ee898): llega al Home y no se cierra; el render va a ~0,3 fps

- Ya no se cae: APP_READY del Home a los ~2 s, primer frame a los 5,2 s, más de 2,5 min abierto sin CRASH (1,6 GB, 45 hilos). El abort de FMOD no volvió.
- Lo malo: 40 presents en 150 s. El vigilante de frames repite "no present for ~500 ms" con último comando `vkGetQueryPoolResults`; la GPU responde al probe.
- Siguiente paso (diagnóstico con alivio): `vkGetQueryPoolResults` y `vkWaitForFences` pasan por funciones propias. Se registran las primeras 20 lecturas de queries (flags, resultado, ms). Si una espera con `VK_QUERY_RESULT_WAIT_BIT` tarda 100 ms o más, las siguientes se piden sin espera (`VK_NOT_READY`). En X86Native, Acquire, Present y WaitForFences avisan cuando tardan 30 ms o más.

### Prueba 17 (6d2f968): Vulkan no es el freno; el render duerme en un futex. Cierre por hilos

- `vkGetQueryPoolResults` nunca bloquea (20 llamadas, 0 ms) y no hay ninguna espera de Vulkan de 30 ms o más. 40 presents en los primeros ~17 s y luego ninguno.
- En el volcado de los 30 s, el hilo que presenta y casi todos los workers esperan en `syscall(202 futex, FUTEX_WAIT_BITSET|PRIVATE)` (libroblox+0x2c38a21 / +0x2c389b5), el planificador de trabajos de Roblox. La GPU está ociosa: el render espera un trabajo o un aviso que no llega.
- A los 147 s: `boost::thread_resource_error: Resource deadlock avoided`. Es `pthread_create` fallando con EAGAIN de la consola (35), que la librería lee como el 35 de Linux (EDEADLK). Con 8 MB de pila por hilo se agotaba hacia el hilo 65.
- Arreglos: pila de 2 MB por hilo (o la pedida si es mayor), un segundo intento con 1 MB, y el error en número de Linux. `pthread_join` y `pthread_detach` también devuelven números de Linux. Cada fallo de creación se registra siempre.
- Diagnóstico: un registro de las esperas de futex en X86Native. Cada 5 s sin frames, el log lista quién espera, cuánto tiempo y si la palabra cambió sin que llegara el wake (`futex: … CHANGED, no wake came`), más el total de esperas y wakes.

### Prueba 18 (1b2c5a8): ningún wake perdido; el render da vueltas

- Igual que antes: 40 presents en ~18 s y luego nada. No hubo cierre en ~121 s y ningún `pthread_create` falló, pero la corrida fue más corta que los 147 s de la prueba 17, así que el arreglo de hilos no queda confirmado.
- El informe de futex muestra 26 hilos dormidos, ninguno con la palabra cambiada: no hay wakes perdidos. Hay unas 1500 esperas por segundo, y el hilo que presenta nunca duerme más de 1 s. Da vueltas esperando una condición que no se cumple.
- Siguiente diagnóstico: cuentas por hilo y por palabra en cada ventana de 5 s (esperas, esperas que vuelven al instante por EAGAIN, wakes; las 16 más activas). El log también nombra el hilo que presenta, para ver en qué palabra gira y quién la toca.
- Compilación: `build-title.sh` prefiere `clang-18`. Un clang más nuevo en el PATH de WSL rompía arm_imports.c (`__va_list_tag`).

### Prueba 19 (943fec0): ¡dentro del juego a ~60 fps! Expulsión por "archivos dañados"

- Roblox x86 entra a jugar: primer frame a los 5,5 s, entra a una place a los 30 s, conexión UDP correcta, teleport a los 75 s. Dentro del juego dibuja 285–300 frames cada 5 s (casi 60 fps). Hasta ~163 s no hubo `thread_resource_error`.
- A los 137 s el servidor lo expulsó: "Roblox has detected missing or corrupted files". Justo antes, la librería abre `/proc/self/maps` y llama a `fstatfs` sobre ese fd con su propia instrucción `syscall` (x86-64 número 138). El mapa de números x86→arm64 no tenía 137/138, así que devolvía ENOSYS.
- Arreglo: `statfs` (137) y `fstatfs` (138) pasan a los mismos `l_statfs`/`l_fstatfs` que ya usa el lado ARM (el FIX-304). La estructura `struct statfs` tiene el mismo formato en x86-64 y arm64.

### Prueba 20 (e35f958): sin expulsión; optimización del futex x86

- Ya no sale "missing or corrupted files": `fstatfs` devuelve 0, entra a la place, hace el teleport y sigue sin cierres en ~170 s. Juego a 57–60 fps la mayor parte, con caídas a 40–50 y algunos frames de 2–4 refrescos (los tirones del 5v5).
- La emulación de futex recibía ~8000 llamadas por segundo, y cada wake despertaba todo un bucket (todos re-comprobaban su palabra).
- Arreglo: X86Native tiene su propio futex. Cada hilo duerme en una condición propia, en la cola del bucket de su palabra, y un wake despierta solo a los primeros `val` que esperan esa palabra. Cubre WAIT/WAIT_BITSET (relativo, absoluto, CLOCK_REALTIME), WAKE/WAKE_BITSET, WAKE_OP y (CMP_)REQUEUE. Probado en el PC: 8 productores y 8 consumidores, 800 000 pasos sin perder ninguno, más el timeout.
- Las cuentas de futex por hilo y palabra solo corren mientras no hay frames (`droid_fx_diag`, que enciende el vigilante); antes corrían en cada llamada. El informe lista las esperas x86 dormidas y avisa si alguna tiene la palabra cambiada.

### Prueba 21 (cdb8905, sin SyncLog): futex sin wakes perdidos; los tirones siguen

- 211 s, place y teleport, sin cuelgues. El informe del futex nuevo: "28 x86 waits asleep now (0 lost)".
- Los fps no cambiaron de forma clara: el juego sostenido va a 59–60 y las caídas llegan en ráfagas (ventanas de 51, 106 y 183 frames entre los 160 y 192 s). La comparación con la prueba 20 no es justa: allí el usuario jugaba y aquí nadie tocaba el control.
- Siguiente: `X86Prof` en tools.txt (junto a X86Native). Un hilo nuestro manda SIGPROF a los hilos de la librería por turno, uno cada 250 µs, y anota dónde está cada uno (su rip y la primera dirección de libroblox en su cadena de frames). No cuenta los que duermen en libkernel. En cada ventana de 5 s con menos de 250 frames, el log da los 20 sitios más ocupados (`x86 prof:`).
- Además se probará `X86Native notrace`: el anillo de rastreo de imports hace un `lock xadd` en un contador compartido en cada llamada de cada hilo (pthread_mutex_lock/unlock, getspecific… cientos de miles por segundo).

### Prueba 22 (dea5b23): las caídas son esperas, no CPU; el atasco del arranque es intermitente

- A (`X86Native notrace`): se quedó en 0 frames tras el arranque, como en las pruebas 17 y 18. B (`notrace` + `X86Prof`): 0 frames entre los 17 y 75 s, y luego se recuperó solo. Entró a la place, hizo el teleport y de 130 a 223 s fue casi perfecto (23 ventanas de 268–300 frames).
- X86Prof: en las 18 ventanas con caída, del 97 al 99,9 % de las muestras están dormidas en libkernel; no hay un sitio que domine. Las caídas son esperas.
- Siguiente: X86Prof también cuenta las muestras dormidas del hilo que presenta, por la dirección de libroblox desde la que espera (`the presenting thread asleep, waiting from …`).

### Prueba 23 (abe5bd6): el hilo que presenta duerme en un futex sin cambios

- Hubo otra vez atasco al arrancar (0 frames de 21 a 50 s, recuperado solo). Luego entró a la place y teleportó; dentro del juego, casi todas las ventanas tienen 288–300 frames.
- X86Prof: en el atasco, el 100 % de las muestras del hilo que presenta están dormidas en libroblox+0x2c38a26 (el `syscall(futex)` sin timeout del planificador de trabajos). En las caídas dentro del juego también salen +0x2694e94, +0x1be059f y +0x266be33.
- La simbolización mostró `arm_futex_real` en ese wait, pero es el futex x86 nuevo (`xfx_futex`, en línea dentro de `arm_futex_real`). El informe dice "0 lost": nadie cambió la palabra en la que duerme. Mientras tanto, cuatro workers se despiertan entre ellos cientos de veces por segundo.
- Siguiente: el informe lista cada espera x86 de 2 s o más, con su hilo, su dirección y su palabra (`futex: thread … asleep … on …`). Con las cuentas por palabra se ve si alguien toca esa dirección.

### Prueba 24: "error de conexión" en pantalla por X86Prof

- Con X86Prof, Roblox mostraba errores de conexión (`HttpError: ConnectFailed` hacia apis/users/thumbnails.roblox.com). El SIGPROF del muestreo llegaba a hilos nuestros: la lista de hilos x86 guardaba los `pthread_t` de hilos ya terminados, y la consola los reutiliza para hilos nuevos, como el hilo que hace el `connect` en segundo plano. El `connect` o el `poll` de ese hilo volvían con EINTR. Conteo por corrida: 191–214 connects con EINTR con X86Prof, 0–2 sin él. Los atascos de esas corridas estaban contaminados por esto.
- Arreglos:
  - un hilo x86 que termina sale de la lista (su hueco se reutiliza), y X86Prof señala bajo el candado de la lista;
  - el `connect` en segundo plano, si una señal corta su espera, sigue esperando con `poll(POLLOUT)` y lee `SO_ERROR`;
  - `poll` de sockets con EINTR por una señal que no es del juego sigue esperando el tiempo restante, como Linux.

### Prueba 25 (50a1170, limpia, sin X86Prof): el atasco del arranque sigue

- Sin errores de red, pero se quedó en 0 frames tras los 22 del inicio durante 240 s, como en la 22A. El atasco no es culpa de X86Prof.
- El hilo que presenta está en `arm_futex_real` (cond wait de libkernel), pero nunca aparece en la lista de durmientes del futex x86 ni tiene waits contados.
- Siguiente: cada hilo marca su sitio dentro del futex x86 (0 fuera, 1 tomando el candado del bucket, 2 dormido en su condición, 3 despertando a otros), su última operación y su nodo (palabra, valor, despertado). El volcado de hilos (STALL en trace.txt) lo escribe para cada hilo.

### Prueba 26 (dc726d4): el hilo que presenta espera un contador que sube 1–2 veces por segundo

- Atasco al arrancar desde la primera corrida. Todos los hilos están dormidos en su condición (sitio 2) y ninguno tiene la palabra cambiada sin wake: no hay candados atorados ni wakes perdidos.
- El hilo que presenta duerme en `FUTEX_WAIT_BITSET|PRIVATE` (op 137) sobre una palabra que sube despacio (262 → 316 en ~30 s). Lo despiertan, pero apenas 1–2 veces por segundo: espera un aviso que llega muy lento, como un contador de frames o de trabajos.
- Siguiente: un anillo con los últimos 4096 wakes (palabra, hilo, momento). El informe lista siempre la espera del hilo que presenta y los últimos wakes sobre su palabra (±64 bytes), con el hilo que los hizo.

### Partida del usuario (2714b2f, 8 min): personajes, sonido y tirones

- Personajes: 32 fallos de `AssetResolutionWorkflow` en assetdelivery, casi todos `wasModerated: true` sobre los mismos 5 ids (más un `AssetDelivery403IncorrectAssetType`). El servidor contestó; son objetos moderados o retirados. No hubo errores de red hacia el CDN ni de decodificación.
- Sonido: la salida abre bien (AAudio 2 canales, float, 48000 Hz → sceAudioOut). Dos sonidos de la interfaz no cargaron al inicio ("Unable to start loading sound in to fmod", antes de abrir la salida) y está el `getDriverInfo FMOD_RESULT:13` de siempre. Sin underruns. Falta saber cómo sonaba para buscar más.
- Tirones: la mayor parte a 285–300 frames por 5 s. Los congelones más largos van tras `vkCreateGraphicsPipelines` (10 veces, promedio 3 s, máximo 8,4 s): el driver compila un pipeline nuevo cuando aparece algo en pantalla. `vkGetQueryPoolResults` sale como último comando, pero se pide sin WAIT y vuelve en 0 ms (medido en las pruebas 17 y 18).
- Arreglo: caché de pipelines entre sesiones. Hay un `VkPipelineCache` nuestro por dispositivo, que se carga de `<juego>/vk_pipeline_cache.bin`. Lo usan los pipelines que el juego crea sin caché propia, sirve de dato inicial a las cachés que crea el juego y recibe con merge las que destruye. Un hilo lo guarda 20 s después de cada pipeline nuevo (archivo temporal y rename). Cada creación de 100 ms o más se registra. Se apaga con tools.txt `NoPipelineCache`.

### f3c5990 se sintió peor que 2714b2f (dicho por el usuario)

- La causa probable: la caché se marcaba como "por guardar" en cada pipeline, aunque saliera de la caché, así que se guardaba cada 20 s mientras se jugaba. `vkGetPipelineCacheData` copia toda la caché bajo el candado del driver y frena cualquier pipeline que se esté creando en ese momento.
- Arreglo: solo cuenta como nuevo un pipeline que tardó 30 ms o más (una compilación de verdad). El guardado ocurre como mucho cada 2 minutos, y solo después de 10 s sin pipelines nuevos.
- Además, como en Android: "Close Game" del quick menu primero le avisa al juego que se va (foco perdido, `onPauseNative`, `onStopNative`) y le da 2 s antes de cerrar, para que Roblox escriba sus cachés (su `shadercachevk.bin`: archivo temporal y rename). Antes la app se cerraba de golpe y Roblox nunca llegaba a guardarlo. Nuestra caché de pipelines queda como respaldo para cuando la consola mata el juego.

### Prueba de 2cee127 y arreglo: caché de pipelines del juego + vigilante de frames menos intrusivo

- En la partida con `2cee127` (3,8 min, 42 ventanas de 5 s: 31 con ≥200 frames, 21 con ≥280 frames) hubo 5 compilaciones largas (`3583 ms`, `940 ms`, `404 ms`, `790 ms`, `704 ms`) y el usuario reportó caídas a ≤6 fps / jalones.
- `Close Game` sí entregó `APP_CMD_LOST_FOCUS`, `APP_CMD_PAUSE` y `APP_CMD_STOP` (Roblox ejecutó `nativeActivity_onStop:` y `SQLite Database::walCheckpoint`), pero **no se creó ni `shadercachevk.bin` ni `vk_pipeline_cache.bin`**:
  - Roblox siempre pasa su propia `VkPipelineCache` (`the game's cache`), nunca `VK_NULL_HANDLE`, así que `pc_for(dev)` nunca se llamaba, `pc_mine` seguía en NULL y el hilo `pc_saver` nunca arrancaba (en `f3c5990` tampoco llegó a guardar nunca; la caché siempre arrancaba con `0 KB`).
  - Además, en cada micro-tirón de 300 ms durante el juego, `x86_frame_watch` encendía `droid_fx_diag` (candado global `fx_stat_lock` en cada `futex` de los ~61 hilos), corría `droid_futex_report()` (bloqueando buckets de futex mientras escribe al log), enviaba un `vkQueueSubmit` + `vkWaitForFences(250 ms)` sobre la cola del juego y hacía `droid_log_flush()` a disco; y a los 30 s mandaba `SIGXCPU` a todos los hilos aunque el juego estuviera a 60 fps.
- Arreglo (`src/vulkan_bridge.c`, `src/gameactivity_host.c`):
  - `b_vkCreatePipelineCache` inicializa `pc_mine`/`pc_saver` y registra las cachés del juego (hasta 16) bajo `pc_lock`, corrigiendo además el log a `KB` (`n >> 10`). `pc_save()` fusiona las cachés activas del juego (`vkMergePipelineCaches`) en `pc_mine` antes de volcar `vk_pipeline_cache.bin` (cada 60 s como mucho tras 10 s sin compilaciones ≥30 ms). `b_vkDestroyDevice` guarda y limpia antes de destruir el dispositivo.
  - `droid_game_going_away()` (`Close Game`) llama a `vulkan_pipeline_cache_flush()` antes de `onStop`, garantizando el guardado de `vk_pipeline_cache.bin` al salir.
  - `x86_frame_watch` solo registra `no present for` desde 1 s y reserva el diagnóstico pesado (`droid_fx_diag`, `droid_futex_report`, `GPU probe`, `STALL`, `droid_log_flush`) para atascos reales de ≥3 s (o siempre con `X86Diag` en `tools.txt`); el volcado de los 30 s solo corre si a los 30 s realmente está atascado (≥2 s sin present).

### Prueba 34 (cc7862e): 58–60 fps estables (300/300 por ventana) y caché guardada (778 KB), pero movida al reabrir

- Qué se vio (`android-52-x86native34-cc7862e.log`):
  - **pid 122** (~10 min, 2 teleports: `17625359962` → `117398147513099`): gran mejora — casi todas las ventanas en 285–300 frames/5 s (muchas rachas seguidas de `300, 0, 0, 0`), **0 congelones >1,05 s** (máximo `no present for 1045 ms` en carga de teleport) y solo 2 compilaciones ≥100 ms (`191 ms`, `331 ms`). `vk_pipeline_cache.bin` se guardó dos veces: `637 KB` y `778 KB` (`1 game cache(s) merged`).
  - **pid 123** (corrida 2): otra vez 270–300 frames/5 s y solo 1 compilación ≥100 ms (`194 ms`), pero arrancó diciendo `the game's pipeline cache started with 0 KB of ours -> 0` y `our pipeline cache -> 0, 0 KB from the last sessions`, y luego guardó `555 KB`.
- Causa: `vulkan_bridge.c` guardaba y leía `vk_pipeline_cache.bin` con `game_path()` (`/app0/data/games/com.roblox.client/`). Al iniciar el siguiente arranque, `game_data_prepare()` (`move_data_out()` en `src/game_settings.c`) movía automáticamente cualquier archivo que no esté en `kept()` a `game_data_dir` (`/data/android-fast/games/com.roblox.client/vk_pipeline_cache.bin`, donde seguía intacto con `796,864` bytes), así que `pc_file_read()` ya no lo encontraba en `game_path()`.
- Arreglo: cambiar `game_path` por `data_path` en `pc_file_read()` y `pc_save()` (`src/vulkan_bridge.c`). Así `move_data_out()` nunca la mueve, se reutiliza la caché de `778 KB` ya guardada en `/data/android-fast/games/com.roblox.client/`, y escribirla ahí es mucho más rápido que en `/app0`.
- Siguiente: subir y comprobar en un arranque que aparezca `the game's pipeline cache started with 778 KB of ours -> 0` (o similar >0 KB) y confirmar con el usuario cómo se siente.

### Arreglo (`35ca8f3`) de carga lenta del Home: `FFlagSlowDownRendering=False` + caché local de `client_settings.json`

- Qué se vio en los logs (`pid 122` y `pid 124`):
  - En `pid 124` (`3db0a17`), la caché de pipelines ya cargó desde el arranque (`the game's pipeline cache started with 774 KB of ours -> 0`, `our pipeline cache -> 0, 774 KB from the last sessions`), entrando a place `17625359962` en 22 s con 0 compilaciones ≥100 ms.
  - El usuario confirmó que va mucho mejor, pero pidió acelerar la carga del Home porque tardaba demasiado.
- Causa (medida en `pid 122` y `pid 124` + desmontaje de `libroblox.so`):
  1. `client_settings.json` trae `"FFlagSlowDownRendering":"True"`. Al arrancar (`t = 1,72 s`), Roblox activa `SurfaceController::RenderJob::setStartupThrottle: true`, que limita el render a **1 fps durante 10 s completos** hasta que salta `startup throttle safety timeout triggered, restoring normal rendering` (`FIntRenderThrottleTimeout`, `t = 11,66 s`). Una vez liberado, el Home queda listo en ~1,4 s.
  2. `rbx_client_settings()` bloqueaba el arranque descargando 1,57 MB de `client_settings.json` por HTTPS y escribiéndolos en `/app0` en cada inicio (~625 ms en `pid 124`).
- Arreglo (`src/gameactivity_host.c`, `rbx_client_settings()`):
  - Pone `"FFlagSlowDownRendering":"False"` al pasar los settings a `nativeInitClientSettings` (desactivable con `RbxSlowStartup` en `tools.txt`).
  - Reutiliza `client_settings.json` en disco inmediatamente si tiene menos de 6 h (con refresco en segundo plano tras 5 s si tiene >30 min, escritura atómica `.new` + `rename`; forzar descarga con `RbxFreshSettings`).
- Siguiente: probar en la PS5 y medir el tiempo hasta que el Home dibuje a 60 fps (esperado: ~4–5 s en vez de ~14–16 s).

### Arreglo (`0ee8067`): control al salir de un juego de vuelta al Home (`returnToLuaApp`)

- Qué se vio (`android-53-x86native35-3db0a17.log`, 3 salidas de juego en `pid 124`–`126`):
  - Al salir de una experiencia hacia el Home (`returnToLuaApp: (stage:UGCGame)` → `setStage: (stage:LuaApp)`), el usuario reportó que el control dejó de navegar el Home, mientras el cursor con touchpad sí funcionaba.
  - En los 3 retornos (`252203`, `256934`, `262663`) ocurrieron dos fallos nuestros sobre `NativeInputInterface`:
    1. Al cambiar a modo cursor (`rbx_gp_switch(0)`), el host llamaba a `nativeGamepadDisconnectEvent(5)`, desconectando el mando en Roblox (en Android real tocar la pantalla nunca desconecta el DualSense). Si el usuario salía del juego desde el cursor, `LuaApp` reanudaba sin mando conectado; y alternar cursor↔mando disparaba `GamepadDisconnected` repetidamente.
    2. Al salir del juego, Roblox registra `Client:Disconnect` dos veces al desmontar la partida vieja. Eso disparaba `rbx_gp_rejoin()` → `rbx_gp_resync()`, que en el mismo microsegundo encolaba `nativeGamepadDisconnectEvent(5)` (asíncrono en el DataModel), llamaba de inmediato a `nativeSetGamepadSupportedKey`/`Motion` (síncronos, antes de que corriera el disconnect) y volvía a encolar `nativeGamepadConnectEventWithGamepadType(5, 2)` (asíncrono) — y al volver desde modo cursor (`rbx_gp_switch(1)` + `rbx_gp_input`), conectaba dos veces seguidas con un disconnect en medio.
- Arreglo (`src/gameactivity_host.c`, `src/android_shim.c`):
  - `rbx_gp_switch(0)` ya solo suelta botones y centra ejes (`rbx_gp_release_all()`), manteniendo el mando conectado en Roblox como en Android (si hace falta el comportamiento viejo: `RbxDisconnectOnCursor` en `tools.txt`).
  - `android_shim.c` llama a `rbx_gp_home_return()` al ver `returnToLuaApp: (stage:UGCGame)`, `leaveUGCGameInternal` u `onLuaAppDidReturn`, suprimiendo durante 10 s el resync espurio por `Client:Disconnect` (el propio `GamepadManager::setDataModel(LuaApp)` de Roblox ya reasocia el mando conectado) y dejando 8 eventos de diagnóstico en el log para confirmar que los botones/ejes llegan al Home.
  - `rbx_gp_resync()` (para teleports reales o reconexión física del control) ahora se hace en dos pasos: desconecta y espera 150 ms (tickeado desde `rbx_gp_tick()`) antes de volver a anunciar teclas, ejes y conexión; y `rbx_gp_switch(1)` limpia cualquier `rbx_gp_rejoin_at` pendiente tras conectar.
- Siguiente: probar en la PS5 (junto con la aceleración del Home de `35ca8f3`) entrando a un juego, saliendo al Home y verificando que el control siga navegando sin tener que usar el cursor ni reiniciar.

### Arreglo (`ca730e4`): sonido en segundas partidas, tirones en juegos pesados y vibración del DualSense (solo fork)

- Qué se vio (`android-53-x86native35-3db0a17.log`, `placeId:107778070777162` «Roba un huevo» y `placeId:95082159892680`):
  1. **Sin sonido al cambiar de juego o tras abrir varios streams:** `AAudioStream_close()` (`src/android_shim.c`) paraba el hilo del stream pero **nunca llamaba a `sceAudioOutClose(s->port)`**. Al iniciar FMOD en cada juego se abren y cierran 4–5 puertos de prueba (`0x20000000`–`0x20000004`), más otros durante la partida (`0x20000005`–`0x20000006`) y el puerto activo al salir. Al superar el límite de 8 puertos `MAIN` de `libSceAudioOut` en PS5, `sceAudioOutOpen` falla y la siguiente partida queda muda.
  2. **Tirones de 1–7 s en juegos con muchos assets/scripts:** `files: 256 fopen` llegó a `4091–10297 ms` (p. ej. `7101.5 ms` en línea `262287`, `10297.1 ms` en `175559`) mientras `path + proc + big-file + console's fopen + log` sumaban solo ~6 ms — el resto se atascaba en `fdopen(proc, "r")` (hasta `845` aperturas de `/proc/self/status` + `844` de `/proc/self/stat` cada 10 s, bloqueadas detrás del candado global de stdio de libc de PS5 cuando `/data` hacía pausas de ~950 ms por `log_writer` cada 50 ms y `mc_writer` escribiendo 800+ archivos por `fopen`/`fwrite`/`fclose`). Además, `healthy_run_check()` desactivaba `log_sync` a los 90 s pero dejaba `droid_log_detail` en 1.
  3. **Vibración del DualSense en Roblox (exclusivo del fork):** `libroblox.so` en Android canaliza tanto `HapticService:SetMotor(Gamepad1, Large/Small, intensidad)` (mediante `HapticProtocol.UpdateSingletonVibration`) como los efectos `HapticEffect` (mediante `HapticProtocol.SetMotorState`) por `MessageBus` + `MobileHaptics`, y solo activa `IsVibrationSupported`/`IsMotorSupported` tras recibir `NativeGLInterface.nativeUpdateMobileHapticsState(true, motorsJson)` o respuestas de `HapticProtocol.SupportsHaptics` / `GetMotors`.
- Arreglos:
  - **Audio (`src/android_shim.c`):** `AAudioStream_close()` libera siempre el puerto con `sceAudioOutClose(s->port)` y `AAudioStream_requestStop()` evita registrar paradas duplicadas si el stream ya estaba detenido.
  - **Tirones y contención de `fopen` (`src/linux_abi.c`, `src/bionic_shim.c`, `src/app_main.c`):**
    - `droid_proc_mem()` + pool en memoria `procfile` (`PROCFILE_MAX 64`) sirven `/proc/self/status`, `/proc/self/stat`, `/proc/self/statm` y `/proc/meminfo` directo desde memoria en `b_fopen()` y todas las funciones `b_f*`, sin abrir archivos en `/app0/data` ni tocar `fdopen()` / candado stdio de libc.
    - `mc_writer` (`src/bionic_shim.c`) y `log_fd` (`src/app_main.c`) pasan a `open`/`write`/`close` POSIX en vez de `FILE*`; `log_writer` vacía cada 250 ms fuera de `SyncLog` y `healthy_run_check()` limpia también `droid_log_detail = 0`.
  - **Vibración DualSense para Roblox (`src/app_main.c`, `src/gameactivity_host.c`, `src/java_layer.c`, `src/android_shim.c`):**
    - `droid_pad_rumble_motors(large, small, ms)` controla independientemente el motor izquierdo (`large`) y derecho (`small`) del DualSense vía `scePadSetVibration`, respeta el ajuste de Vibración del menú rápido y corta al pausar o tras un límite de seguridad de 15 s.
    - `rbx_haptics_init()` se suscribe a `HapticProtocol` (`SupportsHaptics`, `GetMotors`, `UpdateSingletonVibration`, `SetMotorState`) vía `MessageBus_doSubscribeProtocolMethodRequestRaw` (callbacks en `src/java_layer.c`), anuncia los motores `large`/`small` con `nativeUpdateMobileHapticsState(true, ...)` al conectar y al cargar cada juego (`onGameLoaded`), reproduce tanto intensidad continua como waveforms `SetMotorState` a 60 Hz en `rbx_haptics_tick()`, y detiene los motores al volver al Home o pasar a modo cursor (desactivable con `NoRbxHaptics` en `tools.txt`). También se añadió `com.roblox.client` a `VIBRATOR_GAMES` (`Vibrator.cancel`, `VibrationEffect.createPredefined`).
- Siguiente: compilar, subir a la PS5 y probar en «Roba un huevo» (sonido al cambiar entre juegos, fluidez sin picos de `fopen`, y vibración del DualSense).

### Arreglo y prueba (`dfa473d`): Rivals de vuelta a 60 fps, Home en 1,35 s, `/proc/self/oom_score` en memoria y diagnóstico de retorno al Home

- Qué pasó en las corridas intermedias (`pid 132`–`152`, antes de limpiar `tools.txt`):
  1. En `pid 132` (`ca730e4`) se confirmó que `AAudioStream_close()` ya reutiliza los puertos `sceAudioOut` (`0x20000000`/`0x20000001`, sin fugas) y que `DualSense haptics ready` arranca sin fallos; sin embargo, `/proc/self/oom_score` quedó fuera de `droid_proc_mem()` y seguía causando picos `256 fopen` de `1362–7508 ms`.
  2. Otra sesión de pruebas descubrió que `cache/cache/flag_cache.dat` volvía a sobreescribir `FFlagSlowDownRendering=True` después de `nativeInitClientSettings`, y que al volver al Home (`returnToLuaApp`) Roblox caía a ~5 fps si no se llamaba otra vez a `nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams`.
  3. Sin embargo, para rastrear el foco del mando dejó activado **`RbxInputTrace`** (y `RemoteInput`) en `tools.txt` de la PS5: eso parcheaba `FLog::UserInputProfile = 0x0406` en memoria en cada botón presionado y disparó **12,670 líneas de `[FLog::UserInputProfile]` en 68 s** (>1,000/s en `pid 152`), tirando Rivals de **57,3 fps** (`pid 148`, sin `RbxInputTrace`) a **19,3 fps** con congelamientos del hilo de present de hasta **9,6 s** (`pid 150`–`152`).
- Cambios guardados en `dfa473d` (`src/gameactivity_host.c`, `src/android_shim.c`, `src/linux_abi.c`):
  - **Conservados:** escritura atómica de `files/exe/ClientSettings/ClientAppSettings.json` con `{"FFlagSlowDownRendering":"False","FLogUserInputProfile":"0"}` (override local que Roblox lee al final, limpiando además cualquier `"6"` en `flag_cache.dat`) y `rbx_home_refocus_now()` llamando a `nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams` al volver al Home (desactivable con `NoRbxHomeSurface`; `cls` estático sin fuga de `strdup`).
  - **Limpiados:** eliminados `rbx_input_trace()` / `RbxInputTrace` y `RbxInputLog`; `tools.txt` en la PS5 limpiado a solo `X86Native notrace`.
  - **Añadido (`src/linux_abi.c`):** `/proc/self/oom_score`, `oom_score_adj`, `cmdline`, `/proc/cpuinfo`, `/proc/version`, `overcommit_memory`, `randomize_va_space` y `time_in_state` añadidos a `droid_proc_mem()` en memoria.
- Prueba en PS5 (`192.168.1.25`, `pid 499`, `eboot.bin` de `73,184,553` bytes, `486` imports, `tools.txt` = `X86Native notrace`):
  - **Home listo (`APP_READY Home`) en `1,35 s`** (primer cuadro Vulkan en `2,8 s`, sin throttle de 10 s).
  - **`256 fopen` bajó a `4,4–10,5 ms`** (`the console's fopen 0.0 ms`, cero picos de segundos).
  - **Rivals (`placeId:17625359962`):** `280–299` cuadros por ventana de 5 s (**56–59,8 fps**); cero líneas de spam `UserInputProfile`; puertos de audio reutilizados (`0x20000000`/`0x20000001`); `HapticSingletonCb` disparado al entrar.
  - **Volver al Home (`returnToLuaApp` + `UpdateSurfaceApp`):** el Home ya **no** cae a 5 fps (se mantiene clavado en **`300/300` = 60,0 fps**) y el cursor con touchpad funciona, **pero el mando sigue sin mover la selección en LuaApp** tras salir de un juego.
- Siguiente: investigar por qué `LuaApp` ignora la navegación del mando tras `returnToLuaApp` (orden `UpdateSurfaceApp` vs `rbx_gp_connect`, foco de `GuiService.SelectedCoreObject` / `ButtonSelect`, o llamadas Java del ciclo de salida `ExperienceSession`) mientras el resto queda ya estable a 60 fps.

### Arreglos (`32487be`): re-enlace de `UserInput` al volver al Home, crash al desmontar 2.º juego, congelamiento de 38 s en 5vs5 (`.log` `fflush`) y trabada al entrar al 2.º juego (`RenderView` + `shadercachevk`)

- **1) Control y clics al volver al Home (`src/gameactivity_host.c`, `src/android_shim.c`):**
  - *Causa (medida en `pid 501`):* al entrar a una experiencia UGC, `UserInputAndroid` (`ui4` en `libroblox+0x74e8520`, `weak_ptr<DataModel>` en `+0x1370/+0x1378` en v2.749.1427 x86-64) cambia del DataModel del Home (`LuaApp`, `strong=25`) al DataModel del juego. Al volver con `returnToLuaApp`, el DataModel del juego se destruye (`strong=-1`) y `ui4->dataModel` queda expirado, descartando silenciosamente tanto el mando como los clics del touchpad.
  - *Arreglo limpio:* se quitó el experimento `UpdateSurfaceApp` (y los logs temporales). `rbx_capture_lua_dm()` captura `rbx_lua_dm` y `rbx_lua_ctrl` al arrancar (`rbx_gp_connect()`, validado con distancia exacta de símbolos `(gpc - jni) == (0x2cb6cc9 - 0x1fef447)`). Al ver `onLuaAppDidReturn` + 300 ms y expirar el DM viejo (`s4 < 0`, o 5 s máximo), `rbx_home_rebind_tick()` llama a `UserInput::setDataModel(ui4, rbx_lua_dm)` (`+0x22f16c2`) e `Input2::setDataModel` (`+0x212d380` / `+0x22f3608`, con guarda atómica de refcount), y reanuncia el mando 200 ms después. `rbx_gp_home_leave()` apaga la vibración al salir (`returnToLuaApp` / `leaveUGCGameInternal`).
  - *Verificado en PS5 (`pid 503`–`504`):* al salir de Rivals el log registra `UserInput rebound to Home LuaApp DataModel ... (strong -1)` y tanto el mando como los clics vuelven a navegar el Home a 60 fps (`300/300`).
- **2) Cierre al salir de un 2.º juego (`src/vulkan_bridge.c`):**
  - *Causa (`trace.txt` + `llvm-symbolizer-18`):* ante pausas de presentación ≥3 s (como desmontar una partida pesada), `x86_frame_watch` enviaba un fence sintético de prueba (`vkQueueSubmit` + `vkWaitForFences`) que chocaba con el teardown de Vulkan → `SIGSEGV` en `rip 0` dentro de `__vk_sync_wait` / `vk_common_WaitForFences`.
  - *Arreglo:* la sonda de GPU (`probe` / `vkCreateFence`) en `x86_frame_watch` queda restringida a `diag_all` (solo cuando se pide `X86Diag` en `tools.txt`). Verificado sin crashes incluso bajo pausas largas (`pid 503`–`504`).
- **3) Congelamiento de 38 s en teletransporte 5vs5 de Rivals y tirones por log (`src/bionic_shim.c`):**
  - *Causa (`pid 503`, `trace.txt` + `android.log`):* `libroblox+0x205b9a0` abre `files/appData/logs/..._last.log` con `fopen(..., "a")` y en **cada línea** llama a `fputs` + `fputs("\n")` + `fflush(fp)`. En PS5 cada escritura síncrona a `/data/android-fast` tarda **~0,960 s**; al teletransportar al 5vs5 (`placeId:117398147513099`), ~40 líneas en el hilo principal (`0x880f4edc0`) congelaron el juego **38,2 s** → timeout UDP `Disconnect code: 279` (y causaban tirones de ~1 s en partida).
  - *Arreglo:* `bionic_sink` (`FILE*` virtual sin estado ni candados) descarta en memoria las escrituras de `files/appData/logs/*.log` de Roblox (sus líneas ya salen por `__android_log_print` → `android.log` en hilo aparte), y `b_fflush` registra cualquier `fflush()` real ≥100 ms.
  - *Verificado en PS5 (`pid 504`):* arranque al Home en **1,23 s** (primer cuadro Vulkan **2,6 s**); teletransporte 5vs5 en Rivals pasó de **38,2 s + error 279** a **0,43 s** (`Connection accepted`) y carga completa del mapa en **6,5 s** con `0` pausas de `fflush`.
- **4) Trabada al entrar al 2.º juego (`src/gameactivity_host.c`, `src/bionic_shim.c`):**
  - *Causa (`pid 504`, `trace.txt` + `libroblox+0x5f9f399` y `0x6581daa`):* al lanzar el 1.er juego (`stage:InitializedLuaApp`), Roblox conserva `RenderView[1]` (`destroySurfaceView:false`). Al lanzar el 2.º juego (`stage:LuaApp`), el flag `FFlagEnableSeamlessForceOTAUpdate2` hacía llamar a `pauseLuaAppAndDestroyIfNeeded(destroySurfaceView=true)`, destruyendo el dispositivo Vulkan (`RenderView destroyed[1]`): guardar `shadercachevk-*.bin` (1,1 MB) con `fwrite()` bloqueó **76,6 s** en disco PS5 (+ `787 ms` en `frm.cfg`) y tras recrear `RenderView[2]` `RenderJob[_:5]` dejó de presentar cuadros (`no present for 152 s`).
  - *Arreglo:* se añade `"FFlagEnableSeamlessForceOTAUpdate2":"False"` a `ClientAppSettings.json` (y `rbx_json_set_flag`) para que el 2.º juego reutilice `RenderView[1]` igual que el 1.º; y se añaden `/files/appData/frm.cfg` (`sc=3`) y `/cache/shadercachevk-*.bin` (`sc=2`) a `mc_scope()` en memoria con bajada en segundo plano por `mc_writer`.
- Siguiente: probar `32487be` en PS5 entrando a Rivals (5vs5), saliendo al Home, entrando a un 2.º juego y volviendo a salir al Home.

### Arreglos (`536221c`): caché SQLite en RAM (`ramdb`), `/proc` completo en RAM y control de I/O tras juegos pesados

- **1) Bloqueo de 82,3 s al cambiar de juego y carga lenta de assets del Home (`src/linux_abi.c`, `src/libc_extra.c`, `src/bionic_shim.c`, `src/gameactivity_host.c`):**
  - *Causa (capturada en vivo en `pid 134`, `trace.txt` + desensamblado `libroblox+0x22db622` + `android.log`):* tras salir de una experiencia pesada (`placeId:107778070777162`, 3.366 peticiones HTTP/assets), entra el throttle de escritura de `/data` en la PS5 (~955 ms/op). Aunque `l_fsync` ya respondía inmediato, `l_pwrite` seguía escribiendo directo a disco: cada página del WAL de SQLite (`walWriteToLog`) hacía `pwrite(24 B)` + `pwrite(4096 B)` = **~1,91 s por página**. Una transacción de ~43 páginas en `RbxStorageCleanup` bloqueó `rbx-storage.db-wal` **82,3 s** (`vulkan: no present for 82327 ms`) impidiendo recargar assets del Home y causando desconexión al entrar al 2.º juego.
  - *Arreglo (`ramdb`):* mantiene `rbx-storage.db`, `rbx-storage.db-wal` y `rbx-storage.db-journal` en RAM (no `-shm`), interceptando `open`, `pread`/`read`, `pwrite`/`write`/`writev`, `lseek`, `ftruncate`, `fstat`/`stat`/`lstat`, `dup`, `close` y `unlink`/`remove`, conservando el descriptor real para locks `fcntl` y devolviendo `ENODEV` en `mmap` para que SQLite use `pread`/`pwrite`. Un hilo en segundo plano baja snapshots consistentes en bloques secuenciales de 1 MB cada 60 s (pausando durante transiciones y cuando `mc_writer` escribe), y `droid_ramdb_flush()` guarda de forma síncrona a los 250 ms y al final de `Close Game` (`APP_CMD_STOP`, ~117 ms para 22 MB) + `atexit`. Desactivable con `NoRamDb` en `tools.txt`.
- **2) Picos de 1,9–10,4 s de `fopen` en `/proc` cada 40 s y archivos de settings/cache (`src/linux_abi.c`, `src/bionic_shim.c`, `src/android_shim.c`, `src/app_main.c`, `src/gameactivity_host.c`, `src/vulkan_bridge.c`):**
  - *Causa (`pid 133`):* el barrido periódico de Hyperion (`isDebuggerConnected` cada 40 s) abría `/proc/self/maps`, `smaps`, `mounts`, `auxv` y `/sys/*` cayendo a `fdopen` (1,9–10,4 s y freeze Vulkan de ~1 s), además de escrituras síncronas en `IxpSettings.json` (958 ms), `cache/videos/stats` (487–834 ms) y `cache/http/RBX*` (507 ms).
  - *Arreglo:* todo `/proc`, `/sys/*` y `build.prop` servido en memoria con `droid_proc_mem_alloc` y `procfile` dinámico (`smaps` inicia en 512 KB en vez de 24 MB); `IxpSettings.json`, `cache/videos/stats` y `cache/http/RBX*` añadidos a `mc_scope()`; ventana de silencio `droid_io_quiet(12000)` al salir/entrar de juegos y pacing cooperativo entre `mc_writer` y `ul_main` (`UL_MAX` subido a 65536); reinicio correcto de contadores en `open_counted()`; `android.log` sano cada 2 s o 32 KB; `rbx_idle_throttle_off()` desactiva la caída a 1 fps en reposo; y `x86_frame_watch` reinicia `dumped = 0` al reanudar cuadros para capturar atascos posteriores en `trace.txt`.
- **Verificado en PS5 (`pid 135`, `pid 136`, `pid 139`):**
  - `ramdb` cargó `rbx-storage.db` (`22,2 MB`) y `db-wal` (`5,1 MB`, 904 frames recuperados en **2 ms**); tras cerrar con `Close Game` (`flushed [sync]` en **117 ms**), los siguientes arranques abrieron con `wal 0 KB` y **0 corrupción** (`22,3 MB` → `37,1 MB`).
  - `256 fopen` bajó a **1,5–1,6 ms** (`proc 0,7–0,8 ms`, 0 freezes con Hyperion).
  - Ciclo completo probado: juego pesado (`107778070777162`) → salida al Home (**~20 ms** hasta `placeId:0`, assets cargando rápido y **60 fps** `300/300`) → 2.º juego (`115862955981341`) → salida al Home limpia, **0 volcados** en `trace.txt`.
  - Nota observada al probar *Roba un Brainrot* (`pid 136` y `pid 139`): el servidor de Roblox devolvió `HTTP 403 challengedByGcs` en `gamejoin.roblox.com/v1/join-game` (reto anti-bot/WebView/Play Integrity del lado servidor de Roblox, no un bloqueo local).

### Arreglos (`34565c6`): auto-actualización x86-64 completa en PS5 (`config.x86_64` + extracción `libroblox.so`) y hooks dinámicos sin offsets fijos

- **1) Descarga y regeneración automática de `libroblox.so` x86-64 en la PS5 (`src/game_update.c`, `src/apk.h`, `src/apk.c`, `src/x86_probe.c`, `tests/test_game_update.c`):**
  - *Problema:* `game_update.c` descargaba `base` + `config.arm64_v8a` pero descartaba `config.x86_64`, y `x86_probe.c` solo cargaba un `/data/hydroid/x86/libroblox.so` extraído a mano.
  - *Arreglo:* `update_split_wanted()` ahora acepta `config.x86_64` (manteniendo fuera `armeabi` y `x86` 32-bit); `apk_extract_from()` extrae entradas de un `.apk` concreto con escritura atómica `.part` + `rename`; y `x86_sync_from_split()` en `x86_native_load()` detecta la versión de `config.x86_64-*.apk` en `/data/hydroid/games/` frente a `/data/hydroid/x86/version.txt` y regenera `/data/hydroid/x86/libroblox.so` automáticamente en la consola.
- **2) Resolución dinámica sin offsets fijos de `2.749.1427` (`src/gameactivity_host.c`):**
  - `rbx_idle_throttle_off()`: localiza en memoria la cadena `"RenderingThrottleDelayInMS"` en `PT_LOAD` (`PF_X`) y su entrada `FInt` en segmentos escribibles (`len == 26`, entero inicializado).
  - `rbx_resolve_user_input()`: parte del símbolo JNI exportado `nativeGamepadConnectEventWithGamepadType` → resuelve `get_user_input(4)` → escanea `.text` para localizar `(UserInput::setDataModel, get_in2, Input2::setDataModel)` por patrón de llamada → extrae el desplazamiento `ui4->dataModel` del código máquina de `UserInput::setDataModel`.
- **Verificado en PS5 (`pid 165` y `pid 166`):**
  - *Prueba 1 (`pid 165`, descarga desde cero tras respaldar `.apks` y `libroblox.so`):* `game_update_check` bajó los 3 APKs (`213 MB`: base `107 MB`, `arm64_v8a` `50.5 MB`, `x86_64` `55.3 MB`) desde `Roblox-DeployHistory-Updates/android-runner`, verificó las 3 firmas con el certificado oficial de Roblox (`44932ea3...ba1477`), extrajo `lib/x86_64/libroblox.so` (`119,325,568` bytes, BLAKE3 idéntico bit-a-bit `0235dacb...e39f` al original) y escribió `version.txt` (`24086`).
  - Resolución dinámica exacta en RAM: `UserInput resolved dynamically (get_ui +0x20e18b2, ui_set_dm +0x22f16c2, get_in2 +0x212d380, in2_set_dm +0x22f3608, dm_off 0x1370, votes 3)` y `idle throttle off (RenderingThrottleDelayInMS at +0x715ee60, was 0, now 2147483647)`.
  - *Prueba 2 (`pid 166`, segundo arranque):* `release 24086, here 24086` (sin re-descarga ni re-extracción), Home en **0,803 s**, `256 fopen: 1,5–1,6 ms`, Vulkan **300/300** (60,0 fps) y `ramdb` intacto (`47,4 MB`, `wal 0 KB`).

### 2026-12-15 — Integración upstream `d8ee944`, fix 1 FPS en reposo, auto-arquitectura y PR #4
- Merge con `OdobGames/roblox-ps5` `main` (`d8ee944`): identidad real `PlayStation 5 GPU (RADV NAVI21)`,
  16 GB RAM, 24 FastFlags de rendimiento de PS5 y caché en RAM `rbx-cache`.
- Fix en `rbx_idle_throttle_off()` (`src/gameactivity_host.c`): re-aplica `RenderingThrottleDelayInMS = INT_MAX`
  cuando `DynamicFastVariableReloader` lo resetea a los ~120 s (evita caída a 1 FPS en reposo; verificado > 155 s a 60 FPS).
- Selección automática de arquitectura (`src/app_main.c`, `src/x86_probe.c`): usa `X86Native` con imports directos
  por defecto si hay `config.x86_64` o `/data/hydroid/x86/libroblox.so`, y cae automáticamente a ARM64 (dynarmic)
  si falta o si `data/tools.txt` tiene `NoX86Native` / `ForceArm64`.
- Probado en vivo en PS5 (`192.168.1.25`) con Roblox auto-actualizado a `2.750.2046` (`versionCode 25104`):
  auto-x86 sin `tools.txt` (1.04 s, 58–60 FPS), 2 juegos seguidos (59.7 FPS, regreso al Home en 15–26 ms),
  `NoX86Native` (fallback ARM64 dynarmic ok) y `Close Game` (`rbx-storage.db` 56 MB, `wal 0 KB`).
- Documentado en `README.md` (bilingüe ES/EN) y enviado en PR único: https://github.com/OdobGames/roblox-ps5/pull/4.
### 2026-12-15 (fork main) — Puente WebViewProtocol / reto captchav2 (`403 challengedByGcs`) e investigación 100% en PS5 (sin celular)

- **Diagnóstico (`403 challengedByGcs` en *Robar un Brainrot*, `placeId: 109983668079237`):**
  - El rechazo no es Google Play Integrity: al interceptar `WebView.openWindow` se comprobó que `gamejoin.roblox.com/v1/join-game` devuelve un reto genérico `captchav2` (PerimeterX / HUMAN *Mantén pulsado*, `PXbf8PROpW`) en `https://www.roblox.com/challenge/cdn/hybrid?...` con `challenge-metadata-json` codificado en Base64.
  - Cuando el reto se resuelve, `Challenge.js` valida `POST /v2/captcha`, llama a `POST https://apis.roblox.com/challenge/v1/continue` (`challengeType: ""`), ejecuta `window.history.replaceState(...)` dejando la página en blanco e invoca `window.Roblox.Hybrid.Navigation.navigateToFeature`.
- **Implementación local (`src/rbx_webview.h`, `src/rbx_webview.c`, `tests/test_rbx_webview.c`, `src/gameactivity_host.c`, `src/java_layer.c`, `src/web_check.h`, `src/web_check.c`, `src/vulkan_bridge.c`, `src/android_shim.c`):**
  - **Cableado real de `WebViewProtocol` + `AccountProtocol` sobre `MessageBus`:** `MessageBus_setRequestHandlerRaw("WebView", "isAvailable")` → `{"available":true}`; `MessageBus_getMessageId` + `MessageBus_doSubscribeRaw` para `openWindow`, `mutateWindow`, `closeWindow` (y `handleWindowClose` vía `publishRaw`) antes de `WebViewProtocol_initializeAndroidWebViewProtocol()`. Además `Account.deviceIntegrityAvailable` (`{"support":false}`) y `Account.getIntegrityToken` (`{}`), y exención de logs de reto/`403`/`WebView` en `src/android_shim.c`.
  - **Causa raíz resuelta en callbacks JS (`params.params`) y metadatos Base64:** en el bundle oficial `RobloxHybrid`, `Navigation.navigateToFeature(params, callback)` pasa por `autoGenerateNative`, que empaqueta los parámetros por nombre con doble nivel `params`: `{"moduleID":"Navigation","functionName":"navigateToFeature","params":{"params":{"feature":"...","data":{...}}}}`. Sin ese doble `params`, `UniversalAppRobloxHybridEventReceiver` fallaba en `CorePackages.LuauForgeChunks.bundled:1376726: attempt to index nil with 'urlPath'` y `ChallengeHybridWebView` ignoraba los callbacks. Se corrigieron los 5 constructores (`parsed`, `initialized`, `displayed`, `completed`, `abandoned`) y se añadió decodificación Base64 estándar/URL-safe en `sanitize_metadata_json()`.
  - **Overlay QR compacto + redirección HTTP `:9026`:** `QR_OVL_W 420` (`px = 8 * sc`, esquina superior derecha en `src/vulkan_bridge.c`), redirección `302 Found` (`Referrer-Policy: no-referrer`, `Cache-Control: no-store`), atajos de control (**Triángulo** continuar con `challengeCompleted`, **Cuadrado** abrir navegador nativo de PS5, **Círculo** cancelar con `challengeInvalidated` + `handleWindowClose`), contador `rbx_wv_challenge_seq` para retos encadenados (p. ej. Teleport interno) y limpieza garantizada mediante `rbx_webview_reset_ui()` en `rbx_on_experience_leave()` (`gameDidLeave`).
  - **Regla de despliegue detectada (`imports.txt`):** subir siempre `dist/PPSA00000/imports.txt` junto con `eboot.bin`. Un `imports.txt` desfasado hacía que `droid_import_missing("sceSystemServiceLaunchWebBrowser")` diera falso positivo; al subir ambos se verificó `imports: 5 of 485 without code` (`sceSystemServiceLaunchWebBrowser` resuelto).
- **Resultados verificados en la PS5 de pruebas (FW 13.20, `pid 254`..`269`):**
  - **Host ASan + UBSan:** 8/8 suites en verde (`test_rbx_webview: all checks passed`).
  - **Entrada real verificada a *Robar un Brainrot*:** tras completar el captcha en navegador móvil vía QR y pulsar Triángulo, `ChallengeHybridWebView` aceptó `challengeCompleted` sin errores Lua, cerró el reto (`WebView closeWindow`) y entró al servidor (`! Joining game ... place 109983668079237`). El propio juego disparó un 2.º reto `captchav2` a los 2,8 s por un Teleport interno.
  - **Pruebas automatizadas por Remote Play (`pid 269`):** arranque limpio (`vibration on`, `DualSense haptics ready`, `WebViewProtocol bridge ready`); regresión en `[Rivales]` (`placeId:17625359962`, carga en <14 s, regreso al Home con `UserInput rebound` y navegación D-pad funcional); ciclo completo de reto en *Robar un Brainrot* (0 errores Lua `urlPath`, QR compacto verificado en captura `rp_frame`, `curl -D - http://<IP-PS5>:9026/` devuelve `302 Found` hacia `roblox.com/challenge/cdn/hybrid`, cancelación con Círculo limpia el QR al 100%).
- **Investigación objetivo del usuario — hacerlo 100% desde el mismo PS5 (sin celular):**
  - `libSceWebBrowserDialog.sprx`: **no existe** en `/system/common/lib` de la PS5 (FW 13.20); Sony lo retiró.
  - `sceSystemServiceLaunchWebBrowser` (`SceNKWebProcess`, botón Cuadrado): abre sobre el juego, pero su WebKit antiguo fue rechazado en bucle por PerimeterX (`PXbf8PROpW` → *"Inténtalo más tarde"*). Nota: también rechazó Chrome de Windows con mouse; hasta ahora solo pasó con señal táctil real en celular.
  - `kvaps/ProsperoWeb`: WebKit PlayStation antiguo con render CPU Skia (sin JIT ni WebGL y requiere `elfldr:9021` + procesos externos); mismo riesgo frente a PerimeterX.
  - `rikleigh/parallax-browser` (`v0.6.1`, `PPSA99207`, ~195 MB, GPL-3.0): **WPE WebKit moderno** con JIT, WebGL 1/2, WebGPU, composición GPU sobre RADV/Vulkan (el mismo driver de `roblox-ps5`), soporte DualSense/touchpad y modo *in-process*.
- **Siguiente:** antes de integrar ~195 MB de WPE WebKit dentro de `roblox-ps5`, instalar o probar `Parallax Browser` (`PPSA99207`) en la PS5 (y opcionalmente re-probar `Cuadrado` con sesión/touchpad ahora que `sceSystemServiceLaunchWebBrowser` ya resuelve) para confirmar si PerimeterX aprueba el reto desde la consola sin usar celular.
