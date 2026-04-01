#!/usr/bin/env bash
set -euo pipefail

: "${CROSS:=aarch64-none-elf}"
: "${OUT:=baremetal_counter_bench.elf}"

${CROSS}-as -o /tmp/baremetal_counter_bench.o /mnt/data/baremetal_counter_bench.S
${CROSS}-ld -T /mnt/data/baremetal_counter_bench.ld -o "$OUT" /tmp/baremetal_counter_bench.o
${CROSS}-objdump -d "$OUT" > "${OUT%.elf}.dis"

echo "built $OUT"
