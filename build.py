#!/usr/bin/env python3
"""Build the C and C++ standard libraries for Plan 9 into sysroot/. Needs third_party/ (see README.md).

usage: build.py [386|arm64]"""
import glob, os, re, shutil, struct, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

os.chdir(os.path.dirname(os.path.abspath(__file__)))
P9ARCH = sys.argv[1] if len(sys.argv) > 1 else '386'
ARCH = {'386': 'i386', 'arm64': 'aarch64'}[P9ARCH]
T, OBJ, SYS = 'third_party', 'build/' + P9ARCH, 'sysroot/' + P9ARCH
MUSL, CXX, ABI, UNW, RT = (T+'/'+n for n in ('musl', 'libcxx', 'libcxxabi', 'libunwind', 'compiler-rt/lib/builtins'))
TARGET = ('--target=%s-unknown-linux-musl %s -O2 -nostdinc -fno-pic -fno-stack-protector -femulated-tls '
          '-funwind-tables -ffunction-sections -fdata-sections -D__plan9__' % (ARCH, '-march=pentium4' if ARCH == 'i386' else '-mno-outline-atomics')).split()
CLANG = subprocess.check_output(['clang', '-print-resource-dir'], text=True).strip() + '/include'

def sh(cmd, out): open(out, 'w').write(subprocess.check_output(cmd, shell=True, text=True))

def headers():
    inc = SYS + '/include'
    shutil.rmtree(SYS, ignore_errors=True)
    os.makedirs(SYS + '/lib')
    shutil.copytree(MUSL + '/include', inc)
    for d in 'generic', ARCH: shutil.copytree(MUSL + '/arch/%s/bits' % d, inc + '/bits', dirs_exist_ok=True)
    for f in glob.glob(inc + '/**/*.in', recursive=True): os.remove(f)
    sh(f'sed -f {MUSL}/tools/mkalltypes.sed {MUSL}/arch/{ARCH}/bits/alltypes.h.in {MUSL}/include/alltypes.h.in', inc + '/bits/alltypes.h')
    sh(f'cat {MUSL}/arch/{ARCH}/bits/syscall.h.in; sed -n -e s/__NR_/SYS_/p {MUSL}/arch/{ARCH}/bits/syscall.h.in', inc + '/bits/syscall.h')
    os.makedirs(OBJ + '/gen', exist_ok=True)
    open(OBJ + '/gen/version.h', 'w').write('#define VERSION "%s"\n' % open(MUSL + '/VERSION').read().strip())
    v1 = inc + '/c++/v1'
    shutil.copytree(CXX + '/include', v1, ignore=shutil.ignore_patterns('CMakeLists.txt', '*.in'))
    for d in ABI, UNW: shutil.copytree(d + '/include', v1, dirs_exist_ok=True, ignore=shutil.ignore_patterns('CMakeLists.txt', 'mach-o'))
    shutil.copy(CXX + '/vendor/llvm/default_assertion_handler.in', v1 + '/__assertion_handler')
    on = 'MONOTONIC_CLOCK TERMINAL MUSL_LIBC FILESYSTEM RANDOM_DEVICE LOCALIZATION UNICODE WIDE_CHARACTERS'.split()
    site = open(CXX + '/include/__config_site.in').read()
    site = site.replace('#cmakedefine _LIBCPP_ABI_VERSION @_LIBCPP_ABI_VERSION@', '#define _LIBCPP_ABI_VERSION 1')
    site = site.replace('#cmakedefine _LIBCPP_ABI_NAMESPACE @_LIBCPP_ABI_NAMESPACE@', '#define _LIBCPP_ABI_NAMESPACE __1')
    site = site.replace('#cmakedefine _LIBCPP_PSTL_BACKEND_SERIAL', '#define _LIBCPP_PSTL_BACKEND_SERIAL')
    site = site.replace('#cmakedefine _LIBCPP_HARDENING_MODE_DEFAULT @_LIBCPP_HARDENING_MODE_DEFAULT@', '#define _LIBCPP_HARDENING_MODE_DEFAULT 2')
    site = re.sub(r'#cmakedefine01 _LIBCPP_(\w+)', lambda m: '#define _LIBCPP_%s %d' % (m[1], m[1][4:] in on), site)
    site = re.sub(r'#cmakedefine .*|@\w+@', '', site)
    open(v1 + '/__config_site', 'w').write(site)

def musl():
    skip = {'thread', 'internal', 'ldso', 'process'}     # assembly that traps into Linux
    srcs = {}
    for f in glob.glob(MUSL + '/src/*/*.c') + glob.glob(MUSL + '/src/malloc/mallocng/*.c'): srcs[os.path.splitext(f)[0]] = f
    for f in glob.glob(MUSL + f'/src/*/{ARCH}/*.[csS]'):
        d, _, n = f[len(MUSL)+5:].split('/')
        if (d not in skip or n == '__set_thread_area.c') and n != 'restore.s': srcs[MUSL + '/src/' + d + '/' + os.path.splitext(n)[0]] = f
    flags = ['-std=c99', '-ffreestanding', '-D_XOPEN_SOURCE=700', '-w', '-Iport/arch', '-Iport/arch/' + ARCH, f'-I{MUSL}/arch/{ARCH}', f'-I{MUSL}/arch/generic',
             f'-I{OBJ}/gen', f'-I{MUSL}/src/include', f'-I{MUSL}/src/internal', f'-I{SYS}/include']
    return [(f, flags) for f in srcs.values()] + [('port/syscall.c', [x for x in flags if x != '-w' and x != '-std=c99'] + ['-std=gnu11', '-Wall', '-Wno-parentheses', '-Wno-main-return-type'])]

LIBC = ['-isystem', SYS + '/include', '-isystem', CLANG]
LIBCXX = ['-isystem', SYS + '/include/c++/v1'] + LIBC

def builtins():
    skip = re.compile(r'apple|crt(begin|end)|os_version|enable_execute|clear_cache|trampoline|bf|atomic_|eprintf|gcc_personality'
                      + (r'|tf|ti\w?\w?\.c' if ARCH == 'i386' else r'|xf|xc'))
    return [(f, ['-std=c11', '-w', '-I' + RT] + LIBC) for f in glob.glob(RT + '/*.c') if not skip.search(os.path.basename(f))]

def cxx():
    std, out = ['-std=c++23', '-w'], []
    unw = ['-D_LIBUNWIND_IS_BAREMETAL', '-D_LIBUNWIND_HAS_NO_THREADS', f'-I{UNW}/src', f'-I{UNW}/include']
    for f in 'libunwind.cpp', 'UnwindLevel1.c', 'UnwindLevel1-gcc-ext.c', 'UnwindRegistersRestore.S', 'UnwindRegistersSave.S':
        out.append((UNW + '/src/' + f, unw + (std + ['-fno-exceptions', '-fno-rtti'] + LIBCXX if f.endswith('.cpp') else ['-w', '-fexceptions'] + LIBC)))
    abi = std + ['-D_LIBCPP_BUILDING_LIBRARY', '-D_LIBCXXABI_BUILDING_LIBRARY', '-D_LIBCXXABI_HAS_NO_THREADS', '-DLIBCXXABI_USE_LLVM_UNWINDER',
                 f'-I{CXX}/src', f'-I{ABI}/src'] + LIBCXX
    nolib = {'charconv.cpp', 'int128_builtins.cpp', 'atomic.cpp', 'barrier.cpp', 'condition_variable.cpp', 'condition_variable_destructor.cpp',
             'future.cpp', 'mutex.cpp', 'mutex_destructor.cpp', 'shared_mutex.cpp', 'thread.cpp'}    # all but the first two are threads
    noabi = {'cxa_noexception.cpp', 'cxa_thread_atexit.cpp', 'stdlib_new_delete.cpp'}
    out += [(f, abi) for f in glob.glob(ABI + '/src/*.cpp') if os.path.basename(f) not in noabi]
    lib = std + ['-D_LIBCPP_BUILDING_LIBRARY', '-DLIBCXX_BUILDING_LIBCXXABI', '-D_LIBCPP_REMOVE_TRANSITIVE_INCLUDES', f'-I{CXX}/src'] + LIBCXX
    out += [(f, lib) for f in glob.glob(CXX + '/src/*.cpp') + glob.glob(CXX + '/src/filesystem/*.cpp') + glob.glob(CXX + '/src/ryu/*.cpp')
            if os.path.basename(f) not in nolib]
    return out + [('port/charconv.cpp', lib)]

def compile(job):
    src, flags = job
    obj = OBJ + '/' + src.replace('/', '_') + '.o'
    r = subprocess.run(['clang++' if src.endswith('.cpp') else 'clang', *TARGET, *flags, '-c', src, '-o', obj], capture_output=True, text=True)
    return src, obj, r.returncode, r.stderr

def ar(path, objs):
    """Write an archive with a symbol index (Apple's ar can't index ELF files)."""
    members, names, where, pos = [], [], [], 0
    for i, o in enumerate(objs):
        b = open(o, 'rb').read()
        big = ARCH == 'aarch64'
        shoff, = struct.unpack_from('<Q' if big else '<I', b, 40 if big else 32)
        n, = struct.unpack_from('<H', b, 60 if big else 48)
        sh = [struct.unpack_from('<IIQQQQIIQQ' if big else '<10I', b, shoff + (64 if big else 40)*k) for k in range(n)]
        for s in sh:
            if s[1] != 2: continue
            strs = sh[s[6]][4]
            for p in range(s[4], s[4] + s[5], 24 if big else 16):
                if big: nm, info, _, shn = struct.unpack_from('<IBBH', b, p)
                else: nm, _, _, info, _, shn = struct.unpack_from('<IIIBBH', b, p)
                if info >> 4 and shn: names.append(b[strs+nm:b.index(b'\0', strs+nm)]); where.append(pos)
        head = ('%-16s%-12d%-6d%-6d%-8s%-10d' % ('%d/' % i, 0, 0, 0, '644', len(b))).encode() + b'`\n'
        members.append(head + b + b'\n' * (len(b) & 1))
        pos += len(members[-1])
    strs = b'\0'.join(names) + b'\0'
    strs += b'\0' * (len(strs) & 1)
    base = 8 + 60 + 4 + 4*len(names) + len(strs)
    index = struct.pack('>%dI' % (len(names)+1), len(names), *(w + base for w in where)) + strs
    with open(path, 'wb') as f:
        f.write(b'!<arch>\n' + ('%-16s%-12d%-6d%-6d%-8s%-10d' % ('/', 0, 0, 0, '644', len(index))).encode() + b'`\n' + index)
        for m in members: f.write(m)

headers()
libs = {'libc.a': musl() + builtins(), 'libc++.a': cxx()}
failed = 0
with ThreadPoolExecutor(os.cpu_count()) as pool:
    for name, jobs in libs.items():
        objs = []
        for src, obj, code, err in pool.map(compile, jobs):
            if err: print(('FAILED ' if code else 'warning ') + src + '\n' + err[:1500])
            if code: failed += 1
            else: objs.append(obj)
        ar(SYS + '/lib/' + name, objs)
        print('%s: %d of %d files' % (name, len(objs), len(jobs)))
sys.exit(failed != 0)
