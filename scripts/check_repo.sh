#!/usr/bin/env bash
# Bash, scripts/check_repo.sh. Pre-push guard: fails when game content, personal data or build output is present.
# Usage: ./scripts/check_repo.sh        (checks the working tree and everything tracked by git)
set -u
cd "$(dirname "$0")/.."
fail=0
note() { echo "FAIL: $*"; fail=1; }

list_files() { if [ -d .git ]; then git ls-files; else find . -type f -not -path './.git/*' | sed 's|^\./||'; fi; }

bad=$(list_files | grep -Ei '\.(xex|xexp|iso|ipa|toc|sb|cas|log|dmp|p12|pem|key|mobileprovision|a|o|dylib|metallib|spv|mov|mp4|heic|dds|bik)$|(^|/)(initfs_|bf3_diagnostic|bf3_vulkan_metal_trace|ppc_recomp\.[0-9]+\.cpp|seed_shader_cache\.h|AppIcon\.png)')
[ -n "$bad" ] && { note "forbidden files:"; echo "$bad"; }

big=$(list_files | while read -r f; do [ -f "$f" ] && [ "$(stat -c%s "$f" 2>/dev/null || stat -f%z "$f")" -gt 10485760 ] && echo "$f"; done)
[ -n "$big" ] && { note "files over 10 MB:"; echo "$big"; }

pat='(/home/[A-Za-z0-9_.-]+|/var/home/|/Users/[A-Za-z0-9_.-]+|[A-Fa-f0-9]{8}-[A-Fa-f0-9]{16}|BEGIN (RSA |EC |OPENSSH |)PRIVATE KEY|ghp_[A-Za-z0-9]{20,}|AKIA[0-9A-Z]{16}|\b192\.168\.[0-9]+\.[0-9]+\b)'
hits=$(list_files | grep -v '^scripts/check_repo.sh$' | xargs -r grep -InE "$pat" 2>/dev/null | grep -v 'LICENSE:')
[ -n "$hits" ] && { note "personal-data patterns:"; echo "$hits" | cut -c1-160; }

[ $fail -eq 0 ] && echo "OK: nothing sensitive found." || exit 1
