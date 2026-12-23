"""Build and run MicroLink's host unit tests (test/host) on this Windows PC.

Usage: python host_tests.py <microlink tree> <build dir> [ctest -R regex]

The tree is normally the patched copy (.cache/D-microlink). Compiler: MSYS2
UCRT64 gcc. Its MinGW runtime has no AddressSanitizer, so the tests' own
"-fsanitize=address,undefined" is replaced by UBSan in trap mode (no runtime
needed); everything else (-Wall -Wextra -Werror, the sources, the tests) is
the tests' own CMakeLists.txt, unchanged.
"""
import os
import pathlib
import subprocess
import sys

GCC_BIN = pathlib.Path(r'C:\msys64\ucrt64\bin')
CMAKE = pathlib.Path(r'C:\Espressif\tools\cmake\3.30.2\bin\cmake.exe')
CTEST = CMAKE.with_name('ctest.exe')
NINJA = pathlib.Path(r'C:\Espressif\tools\ninja\1.12.1\ninja.exe')
IDF = pathlib.Path(os.environ.get('IDF_PATH', pathlib.Path.home() / 'esp/v5.5/esp-idf'))

# Included right after project(): wraps the two commands that add the
# sanitizer flags.
OVERRIDE = r'''
function(add_compile_options)
  set(opts ${ARGV})
  list(TRANSFORM opts REPLACE "^-fsanitize=address,undefined$" "-fsanitize=undefined")
  _add_compile_options(${opts} -fsanitize-undefined-trap-on-error)
endfunction()
function(add_link_options)
  set(opts ${ARGV})
  list(FILTER opts EXCLUDE REGEX "^-fsanitize=")
  if(opts)
    _add_link_options(${opts})
  endif()
endfunction()
'''


def run(cmd, **kw):
    print('+', ' '.join(str(c) for c in cmd), flush=True)
    return subprocess.run([str(c) for c in cmd], **kw)


def main():
    tree = pathlib.Path(sys.argv[1]).resolve()
    build = pathlib.Path(sys.argv[2]).resolve()
    regex = sys.argv[3] if len(sys.argv) > 3 else None
    build.mkdir(parents=True, exist_ok=True)
    override = build / 'no_asan.cmake'
    override.write_text(OVERRIDE)
    env = dict(os.environ)
    env['PATH'] = os.pathsep.join([str(GCC_BIN), str(NINJA.parent), env['PATH']])
    env.pop('MSYSTEM', None)
    r = run([CMAKE, '-S', tree / 'test' / 'host', '-B', build, '-G', 'Ninja',
             f'-DCMAKE_MAKE_PROGRAM={NINJA.as_posix()}',
             f'-DCMAKE_C_COMPILER={(GCC_BIN / "gcc.exe").as_posix()}',
             f'-DCMAKE_PROJECT_INCLUDE={override.as_posix()}',
             f'-DLWIP_INCLUDE_DIR={(IDF / "components/lwip/lwip/src/include").as_posix()}',
             f'-DCJSON_DIR={(IDF / "components/json/cJSON").as_posix()}'], env=env)
    if r.returncode:
        sys.exit(r.returncode)
    # Keep going: test_nat66 needs <arpa/inet.h>, which MinGW does not have.
    # ctest then reports that one as "Not Run".
    r = run([CMAKE, '--build', build, '--', '-k', '0'], env=env)
    if r.returncode:
        print('host_tests: some targets did not build (see above)', flush=True)
    cmd = [CTEST, '--test-dir', build, '--output-on-failure']
    if regex:
        cmd += ['-R', regex]
    sys.exit(run(cmd, env=env).returncode)


if __name__ == '__main__':
    main()
