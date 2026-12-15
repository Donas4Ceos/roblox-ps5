# Pauta de documentación (para cualquier IA o persona que trabaje en este fork)

Objetivo: que quien llegue después (otra IA, Claude al volver o el usuario) sepa en 5 minutos qué se probó, qué pasó, qué se cambió y qué sigue, sin leer conversaciones. Todo en **español**; los nombres de código, comandos y logs, tal cual.

## 1. Dónde va cada cosa

| Qué | Dónde | Cuándo |
|---|---|---|
| Cada prueba en la PS5 y cada arreglo | `docs/CAMBIOS-FORK.md`: una sección nueva **al final** | En el mismo commit del arreglo, o en uno propio tras leer una prueba |
| Estado general, problemas abiertos, cómo probar | `docs/TRASPASO-X86NATIVE.md` (secciones 5, 7 y 9) | Cuando cambia el estado: algo se arregla, aparece un problema nuevo o cambia la prioridad |
| Por qué el código es así | Comentario **en el código**, junto a la línea | Siempre que el motivo no sea obvio (qué prueba lo mostró, qué pasaba sin esto) |
| Qué hace el commit | Mensaje del commit | Cada commit |
| Bóveda del usuario | `ROBLOX_PS5/ROBLOX_PS5.md` en su Obsidian (PC del usuario) | Cuando hay acceso a su PC: un resumen corto de cada hito |
| Logs | `C:\Users\ceos\Documents\PROYECTOS\roblox-ps5-diag\android-NN-<nombre>.log` y `trace-NN-<nombre>.txt` | Cada prueba (NN sube en 1) |

No crear otros documentos sueltos: si algo no encaja, va en `TRASPASO` o en `CAMBIOS-FORK`.

## 2. Formato de una entrada en CAMBIOS-FORK.md

```markdown
### Prueba N (<commit corto>, <config de tools.txt si no es la de siempre>): <resultado en una frase>

- Qué se vio: datos concretos del log (tiempos, conteos, fps por ventana, líneas clave entre `backticks`).
- Causa: la explicación, y cómo se supo (símbolo, offset, comparación con otra corrida). Si es una hipótesis, decirlo: "probable", "sin confirmar".
- Arreglo (<commit>): qué cambia y en qué archivo/función, en 1–3 viñetas.
- Siguiente: qué medirá la próxima prueba o qué falta.
```

Reglas:
- **El resultado primero**, en el título de la sección. Ejemplo: "dentro del juego a ~60 fps; expulsión por archivos dañados".
- **Números, no adjetivos**: "40 presents en 150 s", no "va lento". "8 de 10 ventanas a 290–300 frames", no "casi siempre bien".
- Toda dirección con su módulo: `libroblox+0x2c38a26`, `eboot+209884` (y la función si se simbolizó: `arm_futex_real`).
- Decir qué **no** era la causa cuando se descartó algo (ahorra repetir la prueba).
- Si una prueba se contaminó (por ejemplo X86Prof rompía la red), anotarlo en la entrada de esa prueba y en la siguiente.
- Lo que dijo el usuario va como tal: "(dicho por el usuario)". Ejemplo: "f3c5990 se sintió peor que 2714b2f (dicho por el usuario)".
- No borrar ni reescribir entradas viejas. Si algo resultó falso, se corrige en una entrada nueva que lo diga.

## 3. Mensajes de commit

- En inglés, en una línea y en presente: qué hace el cambio y, entre paréntesis o tras un guion, por qué. Ejemplo: `x86: raw statfs / fstatfs (137 / 138) served as the ARM side's (were ENOSYS)`.
- Prefijo del área: `x86:`, `vulkan:`, `net:`, `docs:`…
- Terminar con las líneas de atribución que pida el entorno (Co-Authored-By, sesión).
- Un commit = un cambio probable por separado. Si una prueba debe medir dos cosas, mejor dos commits o dos corridas.

## 4. Comentarios en el código

- Explican el **porqué** y la evidencia, no el qué. Ejemplo: `// 2 MB at least: 8 MB each ran out around the 65th thread (stage 22: EAGAIN read as EDEADLK)`.
- Van en el estilo del archivo (este repo comenta en inglés, frases cortas, con la prueba o el juego que lo mostró).
- Si algo es solo diagnóstico, decir cómo se apaga (`tools.txt "NoPipelineCache": off`).

## 5. TRASPASO-X86NATIVE.md: mantenerlo vivo

Al cerrar cada sesión de trabajo, o cuando el usuario lo pida:
- **Sección 5 (estado)**: mover a "Funciona" lo que se confirmó en la PS5; actualizar la lista de problemas abiertos en orden de prioridad, cada uno con su último dato y su próxima idea.
- **Sección 7 (historial)**: añadir el commit con una frase.
- **Sección 9 (siguientes pasos)**: que el primero sea lo que haría uno mañana a primera hora.
- Cambiar la fecha del encabezado.
- Copiar la versión nueva a `/mnt/project-files/roblox-ps5/` si ese espacio existe.

## 6. Qué decirle al usuario (y qué no)

- El usuario trabaja y lee de pasada: **mensajes cortos, en español, sin jerga**. Primero el resultado, luego qué sigue, y si necesita hacer algo, qué y cómo.
- Avisar solo de **avances grandes** (entra al juego, se arregla un cierre, sube el fps) o de cosas que **solo él puede hacer** (cerrar Roblox porque está jugando, contestar una pregunta, confirmar si se siente mejor).
- Las cifras se traducen a su experiencia: "va a 58–60 fps", "se congela 2–8 s cuando aparece algo nuevo".
- Si algo empeoró, decirlo y ofrecer cómo volver (`eboot.bin.<commit>`).
- No pedirle que abra Roblox o haga pruebas si se puede hacer desde la PC.

## 7. Lista rápida al terminar cada prueba

1. Logs guardados con su número.
2. Entrada nueva en `CAMBIOS-FORK.md` (formato de la sección 2).
3. Si hubo arreglo: código con comentario, `sh tests/run.sh`, `bash tools/check-fixes.sh`, commit y push.
4. `TRASPASO-X86NATIVE.md` actualizado si cambió el estado.
5. Mensaje corto al usuario solo si hay avance grande o necesita hacer algo.
6. Roblox cerrado (salvo que el usuario juegue) y `tools.txt` como estaba.
