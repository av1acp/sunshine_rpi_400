#!/usr/bin/env bash
# Generates a unique, checksummed session/resume code: SUN400-YYMMDD-XXXXXX-C
# Usage: tools/session-code.sh           -> prints a new code
#        tools/session-code.sh --verify SUN400-261218-AB12CD-7
set -euo pipefail
alpha=0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ
check() { local s="$1" sum=0 i c idx; for ((i=0;i<${#s};i++)); do c="${s:i:1}"; [[ "$c" == "-" ]] && continue; idx=$(expr index "$alpha" "$c"); sum=$((sum + (idx-1) * (i+1))); done; echo "${alpha:$((sum % 36)):1}"; }
if [[ "${1:-}" == "--verify" ]]; then
  code="${2:?code}"; body="${code%-*}"; given="${code##*-}"
  [[ "$(check "$body")" == "$given" ]] && echo "VALID: $code" || { echo "INVALID: $code"; exit 1; }
  exit 0
fi
rnd=$(head -c 4 /dev/urandom | od -An -tx1 | tr -d ' \n' | tr 'a-f' 'A-F' | cut -c1-6)
body="SUN400-$(date -u +%y%m%d)-$rnd"
echo "$body-$(check "$body")"
