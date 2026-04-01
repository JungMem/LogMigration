# Baremetal CPU/Memory migration spec (minimal baseline)

## 목표
- Baremetal benchmark ELF를 Machine A에서 실행하다가
  trigger로 CPU state + full memory를 Machine B로 넘겨 계속 실행하게 하는 baseline.
- 검증은 `cpu.log` 와 `mem.log` 및 hash sidecar/append lines로 사용자가 직접 비교.

## CPU state 저장/적용
### 저장 시점 (TX)
1. `--migration-trigger-file`가 갱신되면 TX CPU가 trigger를 관측.
2. 모든 참여 CPU를 freeze.
3. 각 thread에 대해 architectural state를 `cpu.log`에 저장.
4. cpu state의 reg/misc hash를 'cpu.log'에 함께 기록.

### 저장 대상
- Thread PC state
  - `pc`, `npc`, `upc`, `nupc`
  - `thumb`, `next_thumb`
  - `aarch64`, `next_aarch64`
  - `size`, `itstate`, `next_itstate`
- Integer register class
- Floating-point register class
- Vector / vector_element / vector_predicate / matrix register class
- Condition-code register class
- ARM misc registers
  - 기존 implementation이 순회하는 misc reg set 전체

### 파일 형식 (`cpu.log`)
- 헤더
  - `LMCPU 1`
  - `META tick <snapshot_tick> num_cpus <N>`
- thread block
  - `THREAD cpu <id> tid <id> status <status> ...`
  - `PCSTATE ...`
  - `REGCLASS <name> ...`
  - `MISC ...`
- append hash lines
  - `REGHASH ...`
  - `MISCHASH ...`
  - `THREADHASH ...`

### 적용 시점 (RX)
1. `--migration-state-file`가 생기거나 갱신되면 RX leader CPU가 감지.
2. 파일을 parse해서 TX의 thread state를 그대로 복원.
3. 각 thread context에 PC state / reg classes / misc regs를 적용.
4. verify hash를 계산해 `rxcpu.log`에 추가.

### CPU hash 검증
- TX가 dump 직후 append:
  - `REGHASH phase=TX_DUMP ...`
  - `MISCHASH phase=TX_DUMP ...`
  - `THREADHASH phase=TX_DUMP ...`
- RX가 load 직후 append:
  - `VERIFY_REGHASH phase=RX_LOAD ...`
  - `VERIFY_MISCHASH phase=RX_LOAD ...`
  - `VERIFY_THREADHASH phase=RX_LOAD ...`

## Memory 저장/적용
### 저장 시점 (TX)
1. `--migration-mem-trigger-file` 파일 변경 관측.
2. full physical memory range를 순회.
3. `mem.log`에 header + raw bytes dump.
4. 전체 range에 대한 FNV-1a 64-bit hash를 계산.

### 저장 대상
- `system.mem_ranges[0]` 기준 full physical memory image
- 최소 baseline에서는 touched-page 최적화 없음

### 파일 형식 (`mem.log`)
- header line
  - `LMMEM 1`
  - `RANGE start <addr> size <bytes>`
  - `TXHASH fnv1a64 <hex>`
- 이후 raw bytes payload
- RX load 후 append
  - `RXHASH fnv1a64 <hex>`
  - `STATUS ok` 또는 mismatch 진단

### 적용 시점 (RX)
1. `--migration-mem-state-file` 감지.
2. header parse 후 range size 검증.
3. raw bytes를 local physical memory에 그대로 write.
4. load 후 full memory hash를 다시 계산해 `rxmem.log` tail에 append.

## Downtime 측정
권장 baseline:
- TX 로그의 `LM_TX_TRIGGER` tick = cutover 시작
- RX 로그의 `LM_RX_ACTIVATE_DONE` tick = cutover 종료
- downtime = `LM_RX_ACTIVATE_DONE.tick - LM_TX_TRIGGER.tick`

제공한 `compute_migration_downtime.py`가 이 두 태그를 파싱.

## 실행 방식
- Machine A / B는 동시에 켜둔다.
- A만 benchmark ELF를 실행한다.
- B는 same ELF로 boot하지만 `migration_start_suspended=True` 상태에서 대기한다.
- trigger 후 A의 `cpu.log`, `mem.log`를 B가 읽고 activate.

## 권장 benchmark 형태
- 단순 baremetal loop 또는 메모리 benchmark
- 예: counter loop, array walk, checksum loop
