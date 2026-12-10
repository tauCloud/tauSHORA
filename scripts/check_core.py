#!/usr/bin/env python3
"""Check that the shared-core files build freestanding (decision D11, RFC 0023 section 9).

    python3 scripts/check_core.py                              # clang++ and g++ from PATH
    python3 scripts/check_core.py --cxx clang++-18 --cxx g++-14

Every file in CORE, and the template instantiations in CHECKS, is compiled on its own by each
compiler with -fno-exceptions -fno-rtti and -Werror. These files may include only core headers and
the standard headers in ALLOWED, and no header they pull in, directly or not, may be one of the
allocating or throwing library headers in FORBIDDEN. The objects built from the .cpp files may
reference only each other and the symbols in RUNTIME: no operator new or delete, no malloc, no C++
ABI runtime (__cxa_*), no type information and no libstdc++ functions. Add new shared-core files to
CORE, and instantiate new core templates in tests/base/core_instances.cpp.
"""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent

CORE = [
    "include/tau/shora/base/byte_io.hpp",
    "include/tau/shora/base/config.hpp",
    "include/tau/shora/base/core.hpp",
    "include/tau/shora/base/result.hpp",
    "include/tau/shora/io/io.hpp",
    "include/tau/shora/meta/journal_format.hpp",
    "include/tau/shora/meta/journal_replay.hpp",
    "src/base/core.cpp",
    "src/meta/journal_format.cpp",
    "src/meta/journal_replay.cpp",
]

# Built only to instantiate the core templates; shora_tests links it but never calls it.
CHECKS = ["tests/base/core_instances.cpp"]

# Symbols the core objects may leave undefined. Kernel builds provide the mem* functions. __cpu_model
# and __cpu_indicator_init come from __builtin_cpu_supports in crc32c (src/base/core.cpp); a kernel
# build supplies its own crc32c instead. Clang lowers a memcmp whose result is only compared with zero
# to bcmp, which the kernel also provides. The linker defines _GLOBAL_OFFSET_TABLE_ for
# position-independent code.
RUNTIME = {
    "_GLOBAL_OFFSET_TABLE_",
    "bcmp",
    "memcmp",
    "memcpy",
    "memmove",
    "memset",
    "__stack_chk_fail",
    "__cpu_model",
    "__cpu_indicator_init",
}

# Standard and compiler headers that neither allocate nor throw. Extend only after checking the
# header in both libstdc++ and the kernel build's needs.
ALLOWED = {
    "array",
    "bit",
    "compare",
    "concepts",
    "cstddef",
    "cstdint",
    "cstring",
    "initializer_list",
    "limits",
    "new",
    "nmmintrin.h",
    "span",
    "type_traits",
    "utility",
}

# Library internals that mean an allocating container, a string, a smart pointer, std::function,
# iostreams or the standard exception classes were pulled in.
FORBIDDEN = re.compile(
    r"/(vector|string|memory|stdexcept|functional|optional|variant|any|map|set|unordered_map|"
    r"unordered_set|deque|list|forward_list|iostream|ostream|istream|sstream|locale|regex|thread|"
    r"mutex|future)$"
    r"|/bits/(allocator|stl_vector|basic_string|stl_tree|hashtable|stl_deque|stl_list|shared_ptr|"
    r"unique_ptr|std_function|ios_base|locale_classes)[^/]*\.h$"
)

INCLUDE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.M)
FLAGS = ["-std=c++20", "-fno-exceptions", "-fno-rtti", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "include")]


def include_problems(path):
    problems = []
    core = {Path(name).as_posix() for name in CORE}
    for kind, name in INCLUDE.findall((ROOT / path).read_text()):
        if name.startswith("tau/shora/"):
            if f"include/{name}" not in core:
                problems.append(f"{path}: includes non-core header <{name}>")
        elif kind == '"' or name not in ALLOWED:
            problems.append(f"{path}: includes <{name}>, which is not on the freestanding allow list")
    return problems


def compile_problems(compiler, path, objects):
    """Compiles one file; a .cpp file's object is left in the `objects` directory for symbol_problems."""
    source = ROOT / path
    with tempfile.TemporaryDirectory() as scratch:
        dependencies = Path(scratch) / "deps"
        # A header's object holds no code worth checking; only .cpp objects are kept.
        output = (Path(scratch) if source.suffix == ".hpp" else objects) / (path.replace("/", "_") + ".o")
        command = [compiler, *FLAGS, "-O2", "-c", "-o", str(output), "-MD", "-MF", str(dependencies)]
        if source.suffix == ".hpp":
            # A header is checked through a translation unit that includes nothing else.
            header = source.relative_to(ROOT / "include").as_posix()
            command += ["-x", "c++", "-"]
            stdin = f"#include <{header}>\n"
        else:
            command.append(str(source))
            stdin = None
        run = subprocess.run(command, cwd=ROOT, input=stdin, capture_output=True, text=True, check=False)
        if run.returncode != 0:
            return [f"{path}: {compiler} failed:\n{run.stderr.rstrip()}"]
        headers = dependencies.read_text().replace("\\\n", " ").split(":", 1)[-1].split()
    return [f"{path}: {compiler} pulls in {header}" for header in headers if FORBIDDEN.search(header)]


def symbols(arguments, path):
    run = subprocess.run(["nm", "-P", *arguments, str(path)], capture_output=True, text=True, check=True)
    return {line.split()[0] for line in run.stdout.splitlines() if line.strip()}


def symbol_problems(compiler, objects):
    paths = sorted(objects.glob("*.o"))
    defined = set().union(*(symbols(["--defined-only"], path) for path in paths))
    problems = []
    for path in paths:
        for symbol in sorted(symbols(["--undefined-only"], path) - defined - RUNTIME):
            problems.append(f"{path.stem}: {compiler} object needs {symbol}, which is not on the core runtime list")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cxx", action="append", help="compiler to check with (repeatable)")
    arguments = parser.parse_args()
    compilers = arguments.cxx or ["clang++", "g++"]
    problems = []
    for compiler in compilers:
        if shutil.which(compiler) is None:
            problems.append(f"compiler {compiler} not found")
    for path in CORE + CHECKS:
        problems += include_problems(path)
    for compiler in compilers:
        if shutil.which(compiler) is None:
            continue
        with tempfile.TemporaryDirectory() as objects:
            for path in CORE + CHECKS:
                problems += compile_problems(compiler, path, Path(objects))
            problems += symbol_problems(compiler, Path(objects))
    if problems:
        print("\n".join(problems))
        return 1
    print(f"{len(CORE)} core files and {len(CHECKS)} instantiation unit build freestanding with {', '.join(compilers)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
