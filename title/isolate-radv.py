#!/usr/bin/env python3
"""Keep RADV's Mesa private beside ps5-opengl's Mesa in one title (ProsperoEden's method).

    python3 title/isolate-radv.py <libvulkan_radeon.ps5.a> <output dir>

Both archives carry Mesa (NIR, util, the GLSL/ACO compilers' C++ templates) under the same names;
linked together, the linker would keep one copy of each and mix the two Mesa versions. Every
symbol the RADV archive defines is renamed (with its uses inside the archive), except its public
Vulkan entry points and the shared C++ runtime identities. The input archive is never changed.

Adapted from EglantinePS5's tools/isolate-radv.py (heydemoura/EglantinePS5, GPL-3.0), which
Hydroid's build-title.sh calls with the source archive and output folder as arguments.
"""
from pathlib import Path
import hashlib
import json
import re
import shutil
import subprocess
import sys

if len(sys.argv) != 3:
    sys.exit(__doc__)
source = Path(sys.argv[1]).resolve()
output = Path(sys.argv[2]).resolve()
output.mkdir(parents=True, exist_ok=True)


def tool(*names):
    for n in names:
        if shutil.which(n):
            return n
    sys.exit(f'isolate-radv: none of {names} found')


NM = tool('llvm-nm-18', 'llvm-nm', 'nm')
OBJCOPY = tool('llvm-objcopy-18', 'llvm-objcopy', 'objcopy')
RANLIB = tool('llvm-ranlib-18', 'llvm-ranlib', 'ranlib')
CXXFILT = tool('llvm-cxxfilt-18', 'llvm-cxxfilt', 'c++filt')


def symbols(path, defined=False):
    cmd = [NM, '-g', '--format=posix']
    if defined:
        cmd.append('--defined-only')
    out = subprocess.run(cmd + [str(path)], check=True, capture_output=True, text=True).stdout
    return {p[0] for line in out.splitlines() if len(p := line.split()) >= 2 and len(p[1]) == 1}


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


defined = sorted(symbols(source, True))
demangled = subprocess.run([CXXFILT], input='\n'.join(defined) + '\n', check=True, capture_output=True,
                           text=True).stdout.splitlines()
assert len(defined) == len(demangled)
# the Vulkan entry points stay as they are (vk_icdGetInstanceProcAddr: the title asks for it by name)
public = {s for s in defined if re.match(r'vk[A-Z]|vk_icd', s)} | {'radv_GetInstanceProcAddr'}
private = []
for name, readable in zip(defined, demangled):
    # A std:: container of aco/GLSL types still belongs to that compiler: renamed too, or the linker
    # may merge it with the other Mesa's. The plain runtime identities are shared.
    shared_cpp = ((re.match(r'^(typeinfo (for|name for) std::|vtable for std::)', readable) and '<' not in readable)
                  or readable.startswith(('operator new', 'operator delete'))
                  or name.startswith(('__cxa_', '__gxx_', '_Unwind_')))
    if name not in public and not shared_cpp:
        private.append(name)
mapping = output / 'symbols.map'
mapping.write_text(''.join(f'{s} hydroid_radv_private_{s}\n' for s in private))
before = digest(source)
target = output / source.name
subprocess.run([OBJCOPY, '--redefine-syms=' + str(mapping), str(source), str(target)], check=True)
subprocess.run([RANLIB, str(target)], check=True)
assert digest(source) == before, 'the input RADV archive changed'
after = symbols(target)
assert not set(private).intersection(after), 'a symbol was not renamed'
assert public.intersection(defined) <= symbols(target, True), 'a public entry point was lost'
(output / 'manifest.json').write_text(json.dumps({
    'source': str(source), 'source_sha256': before, 'isolated_sha256': digest(target),
    'renamed_symbols': len(private), 'public_symbols': sorted(public.intersection(defined)),
}, indent=2) + '\n')
print(f'RADV isolated: {len(private)} symbols renamed; {target}')
