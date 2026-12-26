#!/usr/bin/env python3
"""Static portability checker for include/ and src/.

Checks for POSIX/Linux-only headers and APIs leaking out of the OS abstraction
layer, <windows.h> and min/max macro hazards in public headers, non-UTF-8 path
handling, and hardcoded path separators / absolute POSIX paths.

Usage:
    python3 tools/portability_check.py [--root .] [--strict] [--quiet]

Exit codes:
    0  no ERROR findings (no WARN findings when --strict is set)
    1  ERROR findings present (or WARN with --strict)
    2  invalid root / usage error
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

SCAN_DIRS = ("include", "src")
SOURCE_EXTS = {".h", ".hpp", ".hh", ".c", ".cc", ".cpp", ".cxx", ".inl"}
# OS-specific implementation TUs are allowed to use their native APIs.
EXEMPT_FILES = {
    "src/os/posix.cpp",
    "src/os/posix.hpp",
    "src/platform_posix.cpp",
    "src/platform_posix.hpp",
}
PUBLIC_PREFIX = "include/"


@dataclass(frozen=True)
class Rule:
    code: str
    severity: str  # ERROR / WARN / INFO
    pattern: re.Pattern[str]
    message: str
    scope: str = "all"  # all / public / private


def _re(expr: str) -> re.Pattern[str]:
    return re.compile(expr)


RULES: list[Rule] = [
    # 1. POSIX-only headers
    Rule(
        "POSIX_HEADER",
        "ERROR",
        _re(r'^\s*#\s*include\s*[<"](?:fcntl\.h|sys/file\.h|unistd\.h|sys/stat\.h|'
            r'dirent\.h|pthread\.h|sys/mman\.h|sys/types\.h|sys/wait\.h|'
            r'termios\.h|pwd\.h|grp\.h|poll\.h|semaphore\.h|dlfcn\.h)[>"]'),
        "POSIX-only header; route through platform_u8.hpp / OS adapter TU",
    ),
    # 2. Linux/POSIX-only APIs and macros
    Rule(
        "POSIX_API",
        "ERROR",
        _re(r'(?<![A-Za-z0-9_])(?:::flock|::ftruncate|::pwrite|::pread|::fsync|'
            r'::fdatasync|::getpid|::open|::close|::stat|::lstat|::fstat|::access|'
            r'::unlink|::rmdir|::fork|::mmap|::munmap|::pipe|::getuid|::geteuid)\s*\(|'
            r'\b(?:flock|ftruncate|pwrite|pread|fsync|fdatasync|mmap|munmap|fork)\s*\(|'
            r'\b(?:O_CLOEXEC|O_CREAT|O_RDWR|O_RDONLY|O_WRONLY|O_TRUNC|LOCK_EX|LOCK_NB|'
            r'LOCK_UN|S_IRUSR|S_IWUSR|PROT_READ|MAP_SHARED|MAP_PRIVATE|PTHREAD_)\b'),
        "POSIX/Linux API or macro; must live exclusively in src/os/posix.cpp",
    ),
    Rule(
        "GNU_EXTENSION",
        "ERROR",
        _re(r'__attribute__\s*\(|__builtin_[a-z_]+|__thread\b'),
        "GNU compiler extension; use C++20 standard facilities instead",
    ),
    Rule(
        "PLATFORM_GUARD",
        "WARN",
        _re(r'^\s*#\s*(?:if|ifdef|ifndef).*\b(__linux__|__APPLE__|__GNUC__)\b'),
        "Prefer standard CMake/platform macros (PVS_OS_LINUX / PVS_OS_WINDOWS / _WIN32)",
    ),
    # 3. Windows leak into public headers
    Rule(
        "WINDOWS_IN_PUBLIC_HEADER",
        "ERROR",
        _re(r'^\s*#\s*include\s*[<"](?:windows\.h|WinSock2\.h|winsock2\.h|io\.h|'
            r'handleapi\.h|fileapi\.h|winbase\.h|windowsx\.h)[>"]'),
        "Windows system header must not appear in public headers",
        scope="public",
    ),
    Rule(
        "WINDOWS_KEYWORD_IN_PUBLIC_HEADER",
        "WARN",
        _re(r'\b(?:HANDLE|DWORD|LARGE_INTEGER|OVERLAPPED|CRITICAL_SECTION)\b'),
        "Win32 type leaked into public header; keep behind PIMPL in src/platform_win.cpp",
        scope="public",
    ),
    # 4. min/max macro hazards
    Rule(
        "NOMINMAX_MISSING",
        "WARN",
        _re(r'^\s*#\s*include\s*[<"]windows\.h[>"]'),
        "Define NOMINMAX and WIN32_LEAN_AND_MEAN before <windows.h> in this TU",
        scope="private",
    ),
    Rule(
        "MINMAX_MACRO_RISK",
        "ERROR",
        _re(r'\bstd::(?:min|max)\s*\('),
        "std::min/std::max used in a TU that includes <windows.h> without NOMINMAX",
        scope="private",
    ),
    # 5. UTF-8 path handling
    Rule(
        "NARROW_PATH_STRING",
        "ERROR",
        _re(r'\b(?:std::filesystem::)?path\b[^;\n]*?\.(?:string|generic_string)\s*\('),
        "Narrow path conversion loses UTF-8 on MSVC ANSI code page; use path / u8string()",
    ),
    Rule(
        "ANSI_CODEPAGE",
        "WARN",
        _re(r'\b(?:CP_ACP|CP_OEMCP|GetACP)\b'),
        "ANSI code page conversion breaks non-ASCII paths; use explicit CP_UTF8 or path::u8string()",
    ),
    Rule(
        "MBTWCS_NO_UTF8",
        "WARN",
        _re(r'\bMultiByteToWideChar\s*\((?![^;]*\bCP_UTF8\b)'),
        "MultiByteToWideChar without CP_UTF8 breaks non-ASCII paths",
    ),
    Rule(
        "CHAR8_MIX",
        "WARN",
        _re(r'u8"[^"]*"\s*(?:\+|,|<<)\s*[A-Za-z_][A-Za-z0-9_]*'),
        "char8_t literal mixed with char string; magic constants must be constexpr char[]",
    ),
    Rule(
        "NARROW_C_STREAM",
        "WARN",
        _re(r'\b(?:fopen|std::ifstream|std::ofstream|std::fstream)\s*\([^;\n]*?\.c_str\s*\('),
        "Narrow C/file-stream path on Windows does not interpret UTF-8; pass std::filesystem::path",
    ),
    # 6. Hardcoded path separators / absolute POSIX paths
    Rule(
        "POSIX_ABSOLUTE_PATH",
        "ERROR",
        _re(r'"(?:/mnt/|/tmp/|/home/|/var/|/usr/|/etc/|/opt/)[^"]*"'),
        "Hardcoded POSIX absolute path; take root from caller",
    ),
    Rule(
        "HARDCODED_SEPARATOR",
        "WARN",
        _re(r'"[^"\n]*(?:[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+|/[A-Za-z0-9_.-]+/)[^"\n]*"'),
        "Hardcoded '/' in path literal; compose with std::filesystem::path::operator/",
    ),
    Rule(
        "WINDOWS_SEPARATOR_LITERAL",
        "WARN",
        _re(r'"[^"\n]*\\\\[^"\n]*"'),
        "Hardcoded Windows backslash separator; compose with std::filesystem::path::operator/",
    ),
]


def strip_comments(text: str) -> str:
    """Replace comment bodies with spaces, preserving newlines and string literals."""
    out: list[str] = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if ch == '"' or ch == "'":
                state = "str"
                out.append(ch)
                i += 1
            elif ch == "/" and nxt == "/":
                state = "line_comment"
                out.append("  ")
                i += 2
            elif ch == "/" and nxt == "*":
                state = "block_comment"
                out.append("  ")
                i += 2
            else:
                out.append(ch)
                i += 1
        elif state == "str":
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(nxt)
                i += 2
                continue
            if ch == '"' or ch == "'":
                state = "code"
            i += 1
        elif state == "line_comment":
            if ch == "\n":
                state = "code"
                out.append("\n")
            else:
                out.append(" ")
            i += 1
        else:  # block_comment
            if ch == "*" and nxt == "/":
                state = "code"
                out.append("  ")
                i += 2
            else:
                out.append("\n" if ch == "\n" else " ")
                i += 1
    return "".join(out)


@dataclass
class Finding:
    rel: str
    lineno: int
    code: str
    severity: str
    message: str
    line: str


def scan(root: Path) -> tuple[list[Finding], int]:
    findings: list[Finding] = []
    scanned = 0
    for dirname in SCAN_DIRS:
        base = root / dirname
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in SOURCE_EXTS:
                continue
            rel = path.relative_to(root).as_posix()
            if rel in EXEMPT_FILES:
                continue
            scanned += 1
            cleaned = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
            is_public = rel.startswith(PUBLIC_PREFIX)
            scope = "public" if is_public else "private"
            lines = cleaned.splitlines()
            has_windows_h = any(
                re.match(r'^\s*#\s*include\s*[<"]windows\.h[>"]', ln) for ln in lines
            )
            has_nominmax = any(
                re.match(r'^\s*#\s*define\s+NOMINMAX\b', ln) for ln in lines
            )
            for lineno, line in enumerate(lines, start=1):
                for rule in RULES:
                    if rule.scope != "all" and rule.scope != scope:
                        continue
                    if not rule.pattern.search(line):
                        continue
                    if rule.code == "NOMINMAX_MISSING" and has_nominmax:
                        continue
                    if rule.code == "MINMAX_MACRO_RISK" and not (
                        has_windows_h and not has_nominmax
                    ):
                        continue
                    if rule.code == "NARROW_PATH_STRING" and re.search(
                        r'\.(?:extension|stem)\(\)\.string\s*\(', line
                    ):
                        # ASCII filename component / extension comparison, not path composition.
                        continue
                    if rule.code == "HARDCODED_SEPARATOR":
                        candidates = [
                            lit for lit in re.findall(r'"([^"\\\n]*)"', line)
                            if "/" in lit and not any(c.isspace() for c in lit)
                            and not re.search(r'\b(?:SELECT|INSERT|UPDATE|DELETE|PRAGMA|'
                                              r'CREATE|WHERE|FROM|https?://)\b', lit)
                        ]
                        if not candidates:
                            continue
                    findings.append(
                        Finding(rel, lineno, rule.code, rule.severity, rule.message, line.strip())
                    )
    return findings, scanned


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default=".", help="repository root (default: cwd)")
    parser.add_argument("--strict", action="store_true", help="treat WARN as failure")
    parser.add_argument("--quiet", action="store_true", help="only print summary and errors")
    args = parser.parse_args(argv)

    root = Path(args.root).resolve()
    if not root.is_dir():
        print(f"ERROR: root does not exist or is not a directory: {root}", file=sys.stderr)
        return 2

    findings, scanned = scan(root)
    errors = [f for f in findings if f.severity == "ERROR"]
    warns = [f for f in findings if f.severity == "WARN"]
    threshold_errors = errors + (warns if args.strict else [])

    print(f"portability_check root={root} scanned_files={scanned}")
    print(f"exempt={', '.join(sorted(EXEMPT_FILES))}")
    if not args.quiet:
        for f in findings:
            print(f"[{f.severity}] {f.rel}:{f.lineno} {f.code}: {f.message}")
            print(f"    {f.line}")
    else:
        for f in errors:
            print(f"[{f.severity}] {f.rel}:{f.lineno} {f.code}: {f.message}")
    print(f"summary: ERROR={len(errors)} WARN={len(warns)}")
    if threshold_errors:
        print("RESULT: FAIL")
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
