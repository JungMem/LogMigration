# Baremetal no-disk dist-gem5 run sample

## 1) Install files
```bash
git clone ~
mv ~ ~
```

## 2) Build benchmark
```bash
*(baremetal_counter_bench.S와 baremetal_counter_bench.ld를 수정해 원하는 benchmark 구현 가능)*
/mnt/data/build_baremetal_counter_bench.sh
mv baremetal_counter_bench.elf bench/
```

## 3) Build gem5
```bash
cd ~/gem5
scons build/ARM/gem5.opt -j"$(nproc)"
```

## 4) Start switch
```bash
cd ~/gem5
build/ARM/gem5.opt configs/dist/sw.py \
--dist-sync-start=0t \
--dist-sync-repeat=10000000t \
--is-switch \
--dist-size=2 \
--dist-server-port=2201
```

## 5) Start TX (Machine A)
```bash
cd ~/gem5
build/ARM/gem5.opt configs/example/arm/dist_tx_bigLITTLE.py \
  --cpu-type=atomic --little-cpus=0 --big-cpus=1 \
  --machine-type=VExpress_GEM5_Foundation \
  --kernel=./bench/baremetal_counter_bench.elf *(빌드한 benchmark 위치)* \
  --dist --dist-rank=0 --dist-size=2 \
  --dist-server-name=127.0.0.1 --dist-server-port=2201 \
  --dist-sync-start=0t --dist-sync-repeat=10000000t \
  --migration-trigger-file=/dev/shm/cpu.tri *(cpu가 감시할 file 위치)* \
  --migration-state-file=./cpu.log *(cpu state가 적힐 log file 위치)* \
  --migration-poll-interval=100us \
  --migration-mem-trigger-file=/dev/shm/mem.tri *(mem가 감시할 file 위치)* \
  --migration-mem-state-file=./mem.log *(mem state가 적힐 log file 위치)* \
  2>&1 | tee tx.out
```

## 6) Start RX (Machine B)
```bash
cd ~/gem5
build/ARM/gem5.opt configs/example/arm/dist_rx_bigLITTLE.py \
  --cpu-type=atomic --little-cpus=0 --big-cpus=1 \
  --machine-type=VExpress_GEM5_Foundation \
  --kernel=./bench/baremetal_counter_bench.elf *(빌드한 benchmark 위치)* \
  --dist --dist-rank=1 --dist-size=2 \
  --dist-server-name=127.0.0.1 --dist-server-port=2201 \
  --dist-sync-start=0t --dist-sync-repeat=10000000t \
  --migration-trigger-file=/dev/shm/cpu.tri *(cpu가 감시할 file 위치)* \
  --migration-state-file=./cpu.log *(cpu state가 적힐 log file 위치)* \
  --migration-poll-interval=100us \
  --migration-mem-trigger-file=/dev/shm/mem.tri *(mem가 감시할 file 위치)* \
  --migration-mem-state-file=./mem.log *(mem state가 적힐 log file 위치)* \
  2>&1 | tee rx.out
```

## 7) Trigger migration
```bash
tri.sh *(dev/shm/cpu.tri와 /dev/shm/mem.tri를 수정)*
```

## 8) Compare hashes
```bash
integrity_check/compare_cpu_mem_hashes.sh cpu.log mem.log
integrity_check/compute_migration_downtime.py tx.out rx.out
```
