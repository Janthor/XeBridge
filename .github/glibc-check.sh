#!/bin/sh
# glibc-check.sh MAX FILE...: prints the newest glibc version each binary asks for, and fails if one is above MAX
max=$1
shift
rc=0
for f; do
  syms=$(objdump -T "$f") || exit 1
  v=$(echo "$syms" | grep -o 'GLIBC_[0-9.]*' | cut -c7- | sort -uV | tail -n1)
  [ -n "$v" ] || { echo "$f: no glibc version found"; rc=1; continue; }
  if [ "$(printf '%s\n%s\n' "$v" "$max" | sort -V | tail -n1)" = "$max" ]; then
    echo "$f: glibc $v"
  else
    echo "$f: glibc $v, above $max"
    rc=1
  fi
done
exit $rc
