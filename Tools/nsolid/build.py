"""Build N|Solid's agent into this interpreter, as its _nsolid module.

Run it from the build directory, with the interpreter built there, then run
make again:

    ./configure --enable-shared
    make
    ./python Tools/nsolid/build.py
    make
    make install

It builds gRPC, protobuf and abseil once (NSolid/tools/build-deps.sh), then
the agent with its own CMake, against the headers this interpreter installs,
and writes Modules/Setup.local: a *shared* _nsolid module, linked from that
build. make links it, and make install installs it in lib-dynload, beside
the nsolid package (Lib/nsolid). Tools/nsolid/README.md says more.
"""

import argparse
import json
import os
import shlex
import shutil
import subprocess
import sys
import sysconfig

MARKER = '# Written by Tools/nsolid/build.py'
# What configure writes when there is no Modules/Setup.local.
CONFIGURE_DEFAULT = '# Edit this file for local setup changes'


def fail(message):
    sys.exit(f'Tools/nsolid/build.py: {message}')


def run(cmd, **kwargs):
    print('+', shlex.join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kwargs)


def make_word(word):
    # A word of a make variable: make splits on spaces and expands $.
    if any(c.isspace() for c in word):
        fail(f"make can't take a path with a space in it: {word!r}")
    return word.replace('$', '$$')


def stage_headers(builddir, stage):
    # FindPython wants pyconfig.h beside Python.h, as make install puts
    # them; in a build tree it is in the build directory. So the agent
    # builds against the headers make install would install.
    make = os.environ.get('MAKE', 'make')
    run([make, '--no-print-directory', 'inclinstall', f'DESTDIR={stage}'],
        cwd=builddir, stdout=subprocess.DEVNULL)
    return stage + sysconfig.get_config_var('INCLUDEPY')


def build_agent(srcdir, cmake_build, include_dir, deps, jobs):
    """Builds _nsolid with deps (a prefix, or None for the system's)."""
    # CMake's file API says what it links _nsolid with.
    query = os.path.join(cmake_build, '.cmake', 'api', 'v1', 'query')
    os.makedirs(query, exist_ok=True)
    open(os.path.join(query, 'codemodel-v2'), 'w').close()

    # The interpreter's own compilers.
    cc = shlex.split(sysconfig.get_config_var('CC') or '')
    cxx = shlex.split(sysconfig.get_config_var('CXX') or '')
    if not cc or not cxx:
        fail('the agent needs a C++ compiler: configure found none (CXX)')
    cmd = [
        'cmake', '-S', os.path.join(srcdir, 'NSolid'), '-B', cmake_build,
        '-DCMAKE_BUILD_TYPE=Release',
        f'-DCMAKE_C_COMPILER={cc[0]}',
        f'-DCMAKE_CXX_COMPILER={cxx[0]}',
        f'-DPython_EXECUTABLE={sys.executable}',
        f'-DPython_INCLUDE_DIR={include_dir}',
    ]
    if deps is None:
        cmd += ['-DNSOLID_DEPS=system']
    else:
        cmd += ['-DNSOLID_DEPS=prefix', f'-DNSOLID_DEPS_PREFIX={deps}']
    # The generator is set once, when CMake first configures the directory.
    first = not os.path.exists(os.path.join(cmake_build, 'CMakeCache.txt'))
    if first and shutil.which('ninja'):
        cmd += ['-G', 'Ninja']
    run(cmd)
    run(['cmake', '--build', cmake_build, '--target', '_nsolid',
         '-j', str(jobs)])


def link_inputs(cmake_build):
    """What CMake links _nsolid with, but its compiler's own libraries:
    the objects, then the flags and libraries."""
    with open(os.path.join(cmake_build, 'nsolid-objects.txt')) as f:
        objects = f.read().split()

    reply = os.path.join(cmake_build, '.cmake', 'api', 'v1', 'reply')
    index = max(n for n in os.listdir(reply) if n.startswith('index-'))
    with open(os.path.join(reply, index)) as f:
        codemodel = json.load(f)['reply']['codemodel-v2']['jsonFile']
    with open(os.path.join(reply, codemodel)) as f:
        targets = json.load(f)['configurations'][0]['targets']
    target = next(t for t in targets if t['name'] == '_nsolid')
    with open(os.path.join(reply, target['jsonFile'])) as f:
        link = json.load(f)['link']

    words = []
    for fragment in link['commandFragments']:
        if fragment['role'] not in ('flags', 'libraries', 'libraryPath'):
            continue
        for word in shlex.split(fragment['fragment']):
            # The agent's own libraries are relative to its build.
            if not word.startswith('-') and not os.path.isabs(word):
                word = os.path.join(cmake_build, word)
            words.append(word)
    return objects, words


def write_setup(builddir, cmake_build, objects, words):
    path = os.path.join(builddir, 'Modules', 'Setup.local')
    try:
        with open(path) as f:
            old = f.read()
    except FileNotFoundError:
        old = ''
    if old.strip() not in ('', CONFIGURE_DEFAULT) and \
            not old.startswith(MARKER):
        fail(f'{path} has lines of your own: move them out of the way, '
             f'then run this again')

    archives = [w for w in words if w.endswith('.a')]
    lines = [
        f'{MARKER}: N|Solid\'s agent, linked from its',
        f'# build in {cmake_build}.',
        '# Run the script again after changing NSolid/; empty this file to',
        '# build the interpreter without the agent.',
        'NSOLID_OBJS=' + ' '.join(map(make_word, objects)),
        # The interpreter links shared modules with its C compiler.
        'NSOLID_LIBS=' + ' '.join(map(make_word, words)) + ' -lstdc++',
        'MODULE__NSOLID_LDEPS=$(NSOLID_OBJS) '
        + ' '.join(map(make_word, archives)),
        '',
        '*shared*',
        '_nsolid $(NSOLID_OBJS) $(NSOLID_LIBS)',
    ]
    with open(path, 'w') as f:
        f.write('\n'.join(lines) + '\n')
    print(f'Wrote {path}: run make to link _nsolid.')


def main():
    if not sysconfig.is_python_build():
        fail("run it with the build directory's interpreter: "
             "./python Tools/nsolid/build.py")
    srcdir = os.path.abspath(sysconfig.get_config_var('srcdir'))
    builddir = os.path.abspath(sysconfig.get_config_var('abs_builddir'))

    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument(
        '--deps', metavar='PREFIX',
        default=os.path.join(builddir, 'build', 'nsolid', 'deps'),
        help='where gRPC, protobuf and abseil are, or are built once '
             '(default: %(default)s)')
    parser.add_argument(
        '--system-deps', action='store_true',
        help="link the system's gRPC and protobuf instead, for development "
             "and CI: the agent then needs them installed to run")
    parser.add_argument(
        '-j', '--jobs', type=int, default=os.cpu_count() or 1,
        help='parallel jobs (default: %(default)s)')
    args = parser.parse_args()

    work = os.path.join(builddir, 'build', 'nsolid')
    cmake_build = os.path.join(work, 'cmake')
    deps = None if args.system_deps else os.path.abspath(args.deps)

    if deps is not None:
        # Once per prefix: build-deps.sh does nothing when they are there.
        run(['bash', os.path.join(srcdir, 'NSolid', 'tools', 'build-deps.sh'),
             deps])
    include_dir = stage_headers(builddir, os.path.join(work, 'headers'))
    build_agent(srcdir, cmake_build, include_dir, deps, args.jobs)
    objects, words = link_inputs(cmake_build)
    write_setup(builddir, cmake_build, objects, words)


if __name__ == '__main__':
    main()
