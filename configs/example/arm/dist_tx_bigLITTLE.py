# configs/example/arm/dist_tx_bigLITTLE.py

import argparse
import os

import tx_bigLITTLE as bL

import m5
from m5.objects import *

m5.util.addToPath('../../dist')
import sw


def addDistOptions(parser):
    parser.add_argument('--dist', action='store_true',
                        help='Distributed gem5 simulation.')
    parser.add_argument('--is-switch', action='store_true',
                        help='Run the dist-gem5 Ethernet switch process.')
    parser.add_argument('--dist-rank', default=0, type=int,
                        help='Rank of this node in the dist-gem5 job.')
    parser.add_argument('--dist-size', default=0, type=int,
                        help='Number of nodes in the dist-gem5 job.')
    parser.add_argument('--dist-server-name', default='127.0.0.1', type=str,
                        help='Message server host.')
    parser.add_argument('--dist-server-port', default=2200, type=int,
                        help='Message server port.')
    parser.add_argument('--dist-sync-repeat', default='0us', type=str,
                        help='Repeat interval for dist sync barriers.')
    parser.add_argument('--dist-sync-start', default='1000000000000t', type=str,
                        help='First dist sync barrier tick.')
    parser.add_argument('--ethernet-linkspeed', default='10Gbps', type=str,
                        help='Distributed Ethernet link speed.')
    parser.add_argument('--ethernet-linkdelay', default='10us', type=str,
                        help='Distributed Ethernet link delay.')
    parser.add_argument('--etherdump', default='', type=str,
                        help='Optional pcap dump path.')
    parser.add_argument('--checkpoint-dir', type=str,
                        default=m5.options.outdir,
                        help='Directory to save/read checkpoints.')


def addCpuMigrationOptions(parser):
    parser.add_argument('--migration-trigger-file', default='', type=str,
                        help='Host file watched by TX CPUs for migration trigger.')
    parser.add_argument('--migration-state-file', default='', type=str,
                        help='CPU architectural state file (for example cpu.log).')
    parser.add_argument('--migration-poll-interval', default='100us', type=str,
                        help='Host filesystem polling interval for CPU migration.')


def addMemMigrationOptions(parser):
    parser.add_argument('--migration-mem-trigger-file', default='', type=str,
                        help='Host file watched by SimpleMemory for memory trigger.')
    parser.add_argument('--migration-mem-state-file', default='', type=str,
                        help='Memory state file (for example mem.log).')


def _all_cpus(system):
    cpus = []
    for attr in ('bigCluster', 'littleCluster'):
        cluster = getattr(system, attr, None)
        if cluster is not None and hasattr(cluster, 'cpus'):
            cpus.extend(list(cluster.cpus))
    if hasattr(system, 'cpu'):
        cpus.extend(list(system.cpu))
    # dedup while preserving order
    seen = set()
    unique = []
    for cpu in cpus:
        oid = id(cpu)
        if oid not in seen:
            unique.append(cpu)
            seen.add(oid)
    return unique


def configureCpuMigration(system, options, is_tx):
    role = 'tx' if is_tx else 'rx'
    cpus = _all_cpus(system)
    for cpu in cpus:
        if hasattr(cpu, 'migration_role'):
            cpu.migration_role = role
        if hasattr(cpu, 'migration_trigger_file'):
            cpu.migration_trigger_file = options.migration_trigger_file
        if hasattr(cpu, 'migration_state_file'):
            cpu.migration_state_file = options.migration_state_file
        if hasattr(cpu, 'migration_poll_interval'):
            cpu.migration_poll_interval = options.migration_poll_interval
        if hasattr(cpu, 'migration_start_suspended'):
            cpu.migration_start_suspended = (not is_tx)

    if cpus:
        print(f'info: Configured {len(cpus)} AtomicSimpleCPU objects for {role.upper()} '
              f'migration. trigger={options.migration_trigger_file} '
              f'state={options.migration_state_file}')


def configureMemMigration(system, options, is_tx):
    mem_trigger = options.migration_mem_trigger_file or options.migration_trigger_file
    mem_state = options.migration_mem_state_file
    if not mem_state:
        if options.migration_state_file:
            base = options.migration_state_file
            mem_state = base[:-4] + '.mem.log' if base.endswith('.log') else base + '.mem'
        else:
            mem_state = './mem.log'

    if not hasattr(system, 'mem_ctrls'):
        return

    mems = list(system.mem_ctrls)
    for mem in mems:
        if hasattr(mem, 'enable_log_tx'):
            mem.enable_log_tx = bool(is_tx)
        if hasattr(mem, 'enable_log_rx'):
            mem.enable_log_rx = not bool(is_tx)
        if hasattr(mem, 'log_path'):
            mem.log_path = mem_state
        if hasattr(mem, 'tri_path'):
            mem.tri_path = mem_trigger

    if mems:
        print(f'info: Configured {len(mems)} SimpleMemory objects for {"TX" if is_tx else "RX"} '
              f'migration. trigger={mem_trigger} state={mem_state}')


def addEthernet(system, options):
    dev = IGbE_e1000()
    system.attach_pci(dev)
    system.ethernet = dev

    system.etherlink = DistEtherLink(
        speed=options.ethernet_linkspeed,
        delay=options.ethernet_linkdelay,
        dist_rank=options.dist_rank,
        dist_size=options.dist_size,
        server_name=options.dist_server_name,
        server_port=options.dist_server_port,
        sync_start=options.dist_sync_start,
        sync_repeat=options.dist_sync_repeat)
    system.etherlink.int0 = Parent.system.ethernet.interface

    if options.etherdump:
        system.etherdump = EtherDump(file=options.etherdump)
        system.etherlink.dump = system.etherdump


def main():
    parser = argparse.ArgumentParser(
        description='ARM big.LITTLE with dist-gem5 and minimal CPU/memory migration')
    bL.addOptions(parser)
    addDistOptions(parser)
    addCpuMigrationOptions(parser)
    addMemMigrationOptions(parser)
    options = parser.parse_args()

    if options.is_switch:
        root = Root(full_system=True, system=sw.build_switch(options))
    else:
        root = bL.build(options)
        configureCpuMigration(root.system, options, True)
        configureMemMigration(root.system, options, True)
        addEthernet(root.system, options)

    bL.instantiate(options, checkpoint_dir=options.checkpoint_dir)
    bL.run(options.checkpoint_dir)


if __name__ == '__m5_main__':
    main()
