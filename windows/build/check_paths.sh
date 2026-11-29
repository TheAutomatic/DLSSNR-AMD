#!/bin/bash
# Paths in NR's Windows code are UTF-8 (src/core/nr_path_u8.hpp says why): no call that reads a narrow path in the ANSI
# code page - fopen, the "A" file functions, CP_ACP, std::remove / std::rename, a file stream opened with a narrow string. Fails the build on one.
#   check_paths.sh            (from anywhere; checks windows/src/pe, windows/src/ui, windows/src/core)
set -uo pipefail
cd "$(dirname "$0")/../.."
files=$(ls windows/src/pe/*.cpp windows/src/pe/*.hpp windows/src/pe/*.inl windows/src/ui/*.hpp windows/src/core/*.cpp \
           windows/src/core/*.hpp 2>/dev/null | grep -v -e nr_path_u8.hpp -e nr_path_win.hpp)
bad=$(grep -nP '(?<![:\w])fopen\(|\bstd::fopen\(|\b(GetModuleFileNameA|GetFileAttributesA|GetFileAttributesExA|CopyFileA|CreateDirectoryA|CreateFileA|FindFirstFileA|FindNextFileA|GetPrivateProfileStringA|GetPrivateProfileIntA|WritePrivateProfileStringA|DeleteFileA|MoveFileA|MoveFileExA|LoadLibraryA|LoadLibraryExA|ShellExecuteA|GetFullPathNameA|RemoveDirectoryA)\(|\bCP_ACP\b|\bstd::(remove|rename)\([^)]*c_str\(\)|std::[io]?fstream(\s+\w+)?\s*[({](?!\s*[)}])(?!\s*(nr::u8::path|std::filesystem::path)\()' $files \
      | grep -vP '^\S+:\d+:\s*//')
if [[ -n $bad ]]; then
  echo "check_paths: narrow paths in the ANSI code page (use nr::u8::, src/core/nr_path_win.hpp):" >&2
  echo "$bad" >&2
  exit 1
fi
# Narrow %ls/%ws format wide strings through the C runtime locale (nr_pe_optifix.cpp only passes ASCII module literals L"dxgi.dll" / L"OptiScaler.dll" via m.name; wide format literals like L"...%ls..." in swprintf stay in UTF-16).
wide_files=$(printf '%s\n' "$files" | grep -v -e nr_pe_optifix.cpp)
bad_wide=$(grep -nP '%[0-9.*-]*[lw]s' $wide_files | grep -vP '^\S+:\d+:\s*//' | grep -vP 'L"[^"]*%[0-9.*-]*[lw]s')
if [[ -n $bad_wide ]]; then
  echo 'check_paths: %ls/%ws formats wide strings through the C runtime locale (use nr::u8::narrow + %s):' >&2
  echo "$bad_wide" >&2
  exit 1
fi
echo "check_paths: OK"
