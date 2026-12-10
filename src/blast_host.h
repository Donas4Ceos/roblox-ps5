#ifndef BLAST_HOST_H
#define BLAST_HOST_H

#include "android_shim.h"
#include "soloader.h"

typedef void (*blast_input_sink)(const droid_input_event *);
typedef void (*blast_poll_fn)(blast_input_sink sink);

// An EA "Blast" game library (exports Java_com_ea_blast_AndroidRenderer_NativeOnDrawFrame:
// Plants vs. Zombies FREE, EA's mobile ports of the 2010s).
int blast_detect(so_module *mod);

// Plays com.ea.blast.MainActivity's Java side (and the game activity's own onCreate): EAThread,
// EAIO and StorageDirectory with the app's folders, NativeOnCreate, then a GL thread (as
// MainView's GLSurfaceView) calling NativeOnSurfaceCreated / Changed and NativeOnDrawFrame every
// frame. poll feeds the DualSense in. Never returns unless the natives are missing.
void blast_run(so_module *mod, const char *apk_path, blast_poll_fn poll);

#endif
