#!/bin/sh
# check-fixes.sh — los arreglos que ya están y no se tocan sin leer su documento.
#
#   bash tools/check-fixes.sh              (el arbol de aqui al lado)
#   bash tools/check-fixes.sh <arbol>
#
# Sale 0 si todos siguen en su sitio, 1 con la lista de los que faltan. No arregla nada: solo dice.
set -u
tree=${1:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)}
bad=0

chk() { # chk <archivo> <cadena> <documento> <que es>
    if [ ! -f "$tree/$1" ]; then
        echo "  FALTA  $1 no está (¿árbol equivocado?)"
        bad=$((bad + 1))
        return
    fi
    if grep -qF "$2" "$tree/$1"; then
        echo "  ok     $4"
    else
        echo "  ROTO   $4"
        echo "         falta en $1:  $2"
        echo "         leer        $3"
        bad=$((bad + 1))
    fi
}

echo "árbol: $tree"
chk src/arm_imports.c '{ 43, "statfs" }, { 44, "fstatfs" },' FIX-304.md \
    "el syscall 44 (fstatfs) contestado            [FIX-304]"
chk src/linux_abi.c 'static uint32_t statfs_type_for(const char *path) {' FIX-304.md \
    "el tipo del filesystem depende de la ruta     [FIX-304]"
chk src/linux_abi.c 'static int l_fstatfs(int fd, void *buf) { return l_statfs(fd_path(fd), buf); }' \
    FIX-304.md "fstatfs usa la ruta de su descriptor      [FIX-304]"
chk src/linux_abi.c '[anon:dalvik-jit-code-cache]' FIX-304.md \
    "el caché JIT aparece en /proc/self/maps       [FIX-304]"
chk src/linux_abi.c '/apex/com.android.art/lib64/libart.so' FIX-304.md \
    "libart de un teléfono en el maps falseado     [FIX-304]"
chk src/jni_impl.c 'int jni_build_sdk_int(void) {' FIX-304.md \
    "el nivel de SDK sale de un solo sitio         [FIX-304]"
chk src/game_settings.c 'static const char *const cands[]' ARBOL-UNICO.md \
    "el área rápida se crea si no existe           [ARBOL-UNICO]"
chk src/app_main.c 'library_loose_splits(file, loose, loose_names, APK_MAX)' docs/CAMBIOS-FORK.md \
    "los splits sueltos se cargan con su base      [FORK]"
chk src/net_shim.c 'static unsigned short shadow_n[NB_FDS];' docs/CAMBIOS-FORK.md \
    "el contador UDP no se desborda en 256         [FORK]"
chk src/game_update.c 'apk_verify(path[i], sha, why, sizeof(why)) == 0' docs/CAMBIOS-FORK.md \
    "cada APK descargado se verifica por firma     [FORK]"
chk src/java_layer.c 'return L(jstr(droid_roblox_locale()));' docs/CAMBIOS-FORK.md \
    "Roblox recibe el idioma de la consola         [FORK]"
chk src/gameactivity_host.c 'static void rbx_gp_resync(void)' docs/CAMBIOS-FORK.md \
    "el mando se anuncia de nuevo tras teleport    [FORK]"
chk src/app_main.c 'pad_reopen("controller away", 0)' docs/CAMBIOS-FORK.md \
    "el control se reabre si se desconecta         [FORK]"
chk src/linux_abi.c 'static void vres_unmap_part(vreserve *v, const void *addr, size_t len)' docs/CAMBIOS-FORK.md \
    "reservas liberadas por partes se devuelven    [FORK]"
chk src/arm_imports.c 'return sort_in_guest(name, thunk);' docs/CAMBIOS-FORK.md \
    "qsort / bsearch como código ARM (Roblox)      [FORK]"
chk src/app_main.c 'so_module *m = x86_native_load();' docs/CAMBIOS-FORK.md \
    "X86Native: Roblox x86-64 nativo (opcional)    [FORK]"

if [ $bad = 0 ]; then
    echo "todo en su sitio."
else
    echo "$bad cosa(s) fuera de sitio."
fi
exit $([ $bad = 0 ] && echo 0 || echo 1)