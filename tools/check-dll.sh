#!/usr/bin/env bash
# Verify the plugin DLL only imports obs.dll, KERNEL32.dll and UCRT api-sets, and exports obs_module_load.
set -euo pipefail
DLL="${1:?usage: tools/check-dll.sh <dll>}"
bad=$(objdump -p "$DLL" | awk '/DLL Name:/ {print $3}' | grep -viE '^(obs\.dll|KERNEL32\.dll|USER32\.dll|GDI32\.dll|gdiplus\.dll|ole32\.dll|dwmapi\.dll|WINHTTP\.dll|WS2_32\.dll|SHELL32\.dll|CRYPT32\.dll|bcrypt\.dll|api-ms-win-crt-[a-z0-9-]+\.dll)$' || true)
if [ -n "$bad" ]; then echo "FAIL: unexpected imports: $bad"; exit 1; fi
exports=$(objdump -p "$DLL")
grep -qE '\] obs_module_load$' <<<"$exports" || { echo "FAIL: obs_module_load not exported"; exit 1; }
echo OK
