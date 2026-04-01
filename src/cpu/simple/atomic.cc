/*
 * Copyright 2014 Google, Inc.
 * Copyright (c) 2012-2013,2015,2017-2020 ARM Limited
 * All rights reserved.
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2002-2005 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "cpu/simple/atomic.hh"
#include "debug/LiveMig.hh"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

#include "arch/arm/regs/misc.hh"
#include "arch/generic/decoder.hh"
#include "base/cprintf.hh"
#include "base/logging.hh"
#include "base/output.hh"
#include "cpu/exetrace.hh"
#include "cpu/utils.hh"
#include "debug/Drain.hh"
#include "debug/ExecFaulting.hh"
#include "debug/SimpleCPU.hh"
#include "mem/packet.hh"
#include "mem/packet_access.hh"
#include "mem/physical.hh"
#include "params/BaseAtomicSimpleCPU.hh"
#include "sim/faults.hh"
#include "sim/full_system.hh"
#include "sim/system.hh"

namespace gem5
{

std::vector<AtomicSimpleCPU *> AtomicSimpleCPU::migrationCpuRegistry;
bool AtomicSimpleCPU::migrationTxFrozenGlobal = false;
bool AtomicSimpleCPU::migrationRxStateLoadedGlobal = false;
bool AtomicSimpleCPU::migrationRxMemoryReadyGlobal = false;
bool AtomicSimpleCPU::migrationRxActivatedGlobal = false;

namespace
{

constexpr uint64_t FnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t FnvPrime = 1099511628211ULL;
constexpr unsigned WakeTraceBudget = 64;

std::map<int, unsigned> migrationTickTraceBudget;

std::string
normalizeMigrationRole(const std::string &role)
{
    std::string out(role);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return out;
}

std::string
pendingSnapshotPath(const std::string &path)
{
    return path + ".pending";
}

std::string
tmpSnapshotPath(const std::string &path)
{
    return path + ".tmp";
}

std::string
readyManifestPath(const std::string &path)
{
    return path + ".ready";
}

std::string
tmpReadyManifestPath(const std::string &path)
{
    return readyManifestPath(path) + ".tmp";
}

bool
writeTextFileAtomically(const std::string &final_path,
                        const std::string &text,
                        std::string &error)
{
    const std::string tmp_path = final_path + ".tmp";

    std::ofstream os(tmp_path.c_str(), std::ios::out | std::ios::trunc);
    if (!os.is_open()) {
        error = csprintf("cannot open '%s': %s", tmp_path, std::strerror(errno));
        return false;
    }

    os << text;
    os.flush();
    os.close();

    if (!os) {
        error = csprintf("failed to write '%s'", tmp_path);
        return false;
    }

    std::remove(final_path.c_str());
    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        error = csprintf("rename %s -> %s failed: %s",
                         tmp_path, final_path, std::strerror(errno));
        return false;
    }

    return true;
}

template <class RegClassT>
size_t
regClassIterCount(const RegClassT *reg_class)
{
    size_t count = 0;
    for (const auto &id : *reg_class) {
        ++count;
    }
    return count;
}

uint64_t
fnv1aUpdate(uint64_t hash, const uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= FnvPrime;
    }
    return hash;
}

std::string
bytesToHex(const uint8_t *data, size_t size)
{
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    for (size_t i = 0; i < size; ++i) {
        os << std::setw(2) << static_cast<unsigned>(data[i]);
    }
    return os.str();
}

bool
hexToBytes(const std::string &hex, std::vector<uint8_t> &out)
{
    if ((hex.size() % 2) != 0) {
        return false;
    }

    out.clear();
    out.reserve(hex.size() / 2);

    for (size_t i = 0; i < hex.size(); i += 2) {
        char buf[3] = {hex[i], hex[i + 1], '\0'};
        char *end = nullptr;
        errno = 0;
        unsigned long value = std::strtoul(buf, &end, 16);
        if (errno != 0 || end == nullptr || *end != '\0' || value > 0xffUL) {
            return false;
        }
        out.push_back(static_cast<uint8_t>(value));
    }

    return true;
}

bool
parseUnsigned(const std::string &text, uint64_t &value)
{
    char *end = nullptr;
    errno = 0;
    value = std::strtoull(text.c_str(), &end, 0);
    return errno == 0 && end != nullptr && *end == '\0';
}

std::string
hexValue(uint64_t value)
{
    std::ostringstream os;
    os << "0x" << std::hex << value;
    return os.str();
}

uint64_t
fileStamp(const std::string &path)
{
    if (path.empty()) {
        return 0;
    }

    struct stat st;
    if (::stat(path.c_str(), &st) != 0) {
        return 0;
    }

    const uint64_t sec = static_cast<uint64_t>(st.st_mtime);
    uint64_t nsec = 0;
#if defined(__APPLE__)
    nsec = static_cast<uint64_t>(st.st_mtimespec.tv_nsec);
#elif defined(_DEFAULT_SOURCE) || defined(_POSIX_C_SOURCE) || \
      defined(_GNU_SOURCE) || defined(_BSD_SOURCE) || defined(_SVID_SOURCE)
    nsec = static_cast<uint64_t>(st.st_mtim.tv_nsec);
#endif

    return (sec << 32) ^ nsec ^ static_cast<uint64_t>(st.st_size);
}

const char *
statusName(ThreadContext::Status status)
{
    switch (status) {
      case ThreadContext::Active:
        return "Active";
      case ThreadContext::Suspended:
        return "Suspended";
      case ThreadContext::Halting:
        return "Halting";
      case ThreadContext::Halted:
        return "Halted";
      default:
        return "Unknown";
    }
}

struct ThreadSnapshot
{
    int cpuId = -1;
    int tid = -1;
    int contextId = -1;
    int threadId = -1;
    int status = static_cast<int>(ThreadContext::Suspended);
    Addr pc = 0;
    MicroPC upc = 0;
    unsigned scFailures = 0;
    int locked = 0;
    int stayAtPc = 0;
    std::map<std::string, std::map<int, std::string>> regs;
    std::map<int, uint64_t> misc;
};

using SnapshotMap = std::map<std::pair<int, int>, ThreadSnapshot>;

bool
readSnapshotFile(const std::string &path, SnapshotMap &snapshots,
                 Tick &snapshotTick, size_t &numCpus,
                 std::string &error)
{
    std::ifstream is(path.c_str());
    if (!is.is_open()) {
        error = csprintf("cannot open '%s': %s", path, std::strerror(errno));
        return false;
    }

    std::string magic;
    int version = 0;
    if (!(is >> magic >> version)) {
        error = "missing LMCPU header";
        return false;
    }
    if (magic != "LMCPU" || version != 1) {
        error = csprintf("unexpected header magic=%s version=%d",
                         magic, version);
        return false;
    }

    snapshots.clear();
    snapshotTick = 0;
    numCpus = 0;

    std::string line;
    std::getline(is, line); // consume remainder of header line

    ThreadSnapshot *current = nullptr;

    while (std::getline(is, line)) {
        if (line.empty()) {
            continue;
        }

        std::istringstream ls(line);
        std::string tag;
        ls >> tag;

        if (tag == "META") {
            std::string tickLabel;
            std::string cpuLabel;
            uint64_t tickValue = 0;
            uint64_t cpuValue = 0;
            std::string tickToken;
            std::string cpuToken;

            ls >> tickLabel >> tickToken >> cpuLabel >> cpuToken;
            if (tickLabel != "tick" || cpuLabel != "num_cpus" ||
                !parseUnsigned(tickToken, tickValue) ||
                !parseUnsigned(cpuToken, cpuValue)) {
                error = csprintf("bad META line: %s", line);
                return false;
            }

            snapshotTick = static_cast<Tick>(tickValue);
            numCpus = static_cast<size_t>(cpuValue);
        } else if (tag == "CPU") {
            // Informational only. THREAD entries are authoritative.
            continue;
        } else if (tag == "THREAD") {
            ThreadSnapshot snap;
            std::string cpuLabel, tidLabel, statusLabel, contextLabel;
            std::string threadLabel, pcLabel, upcLabel, scLabel;
            std::string lockedLabel, stayLabel;
            std::string cpuToken, tidToken, statusToken, contextToken;
            std::string threadToken, pcToken, upcToken, scToken;
            std::string lockedToken, stayToken;
            uint64_t value = 0;

            ls >> cpuLabel >> cpuToken
               >> tidLabel >> tidToken
               >> statusLabel >> statusToken
               >> contextLabel >> contextToken
               >> threadLabel >> threadToken
               >> pcLabel >> pcToken
               >> upcLabel >> upcToken
               >> scLabel >> scToken
               >> lockedLabel >> lockedToken
               >> stayLabel >> stayToken;

            if (cpuLabel != "cpu" || tidLabel != "tid" ||
                statusLabel != "status" || contextLabel != "context" ||
                threadLabel != "thread" || pcLabel != "pc" ||
                upcLabel != "upc" || scLabel != "scfail" ||
                lockedLabel != "locked" || stayLabel != "stayatpc") {
                error = csprintf("bad THREAD labels: %s", line);
                return false;
            }

            if (!parseUnsigned(cpuToken, value)) {
                error = csprintf("bad cpu id in line: %s", line);
                return false;
            }
            snap.cpuId = static_cast<int>(value);

            if (!parseUnsigned(tidToken, value)) {
                error = csprintf("bad tid in line: %s", line);
                return false;
            }
            snap.tid = static_cast<int>(value);

            if (!parseUnsigned(statusToken, value)) {
                error = csprintf("bad status in line: %s", line);
                return false;
            }
            snap.status = static_cast<int>(value);

            if (!parseUnsigned(contextToken, value)) {
                error = csprintf("bad context in line: %s", line);
                return false;
            }
            snap.contextId = static_cast<int>(value);

            if (!parseUnsigned(threadToken, value)) {
                error = csprintf("bad thread id in line: %s", line);
                return false;
            }
            snap.threadId = static_cast<int>(value);

            if (!parseUnsigned(pcToken, value)) {
                error = csprintf("bad pc in line: %s", line);
                return false;
            }
            snap.pc = static_cast<Addr>(value);

            if (!parseUnsigned(upcToken, value)) {
                error = csprintf("bad upc in line: %s", line);
                return false;
            }
            snap.upc = static_cast<MicroPC>(value);

            if (!parseUnsigned(scToken, value)) {
                error = csprintf("bad scfail in line: %s", line);
                return false;
            }
            snap.scFailures = static_cast<unsigned>(value);

            if (!parseUnsigned(lockedToken, value)) {
                error = csprintf("bad locked field in line: %s", line);
                return false;
            }
            snap.locked = static_cast<int>(value);

            if (!parseUnsigned(stayToken, value)) {
                error = csprintf("bad stayatpc field in line: %s", line);
                return false;
            }
            snap.stayAtPc = static_cast<int>(value);

            current = &snapshots[{snap.cpuId, snap.tid}];
            *current = snap;
        } else if (tag == "REG") {
            if (current == nullptr) {
                error = csprintf("REG outside THREAD section: %s", line);
                return false;
            }

            std::string className;
            std::string indexToken;
            std::string valueHex;
            uint64_t indexValue = 0;
            ls >> className >> indexToken >> valueHex;
            if (className.empty() || valueHex.empty() ||
                !parseUnsigned(indexToken, indexValue)) {
                error = csprintf("bad REG line: %s", line);
                return false;
            }
            current->regs[className][static_cast<int>(indexValue)] = valueHex;
        } else if (tag == "MISC") {
            if (current == nullptr) {
                error = csprintf("MISC outside THREAD section: %s", line);
                return false;
            }

            std::string indexToken;
            std::string valueToken;
            uint64_t indexValue = 0;
            uint64_t miscValue = 0;
            ls >> indexToken >> valueToken;
            if (!parseUnsigned(indexToken, indexValue) ||
                !parseUnsigned(valueToken, miscValue)) {
                error = csprintf("bad MISC line: %s", line);
                return false;
            }
            current->misc[static_cast<int>(indexValue)] = miscValue;
        } else if (tag == "REGHASH" || tag == "MISCHASH" ||
                   tag == "THREADHASH" || tag == "VERIFY_REGHASH" ||
                   tag == "VERIFY_MISCHASH" || tag == "VERIFY_THREADHASH") {
            continue;
        } else if (tag == "ENDTHREAD") {
            current = nullptr;
        } else if (tag == "END") {
            return true;
        } else {
            error = csprintf("unknown tag '%s' in line: %s", tag, line);
            return false;
        }
    }

    return true;
}


bool
applyArmMiscSideEffects(ThreadContext *tc, const ThreadSnapshot &snap)
{
    static const std::vector<RegIndex> ordered_misc_regs = {
        ArmISA::MISCREG_CPACR_EL1,
        ArmISA::MISCREG_CONTEXTIDR,
        ArmISA::MISCREG_MAIR0,
        ArmISA::MISCREG_MAIR1,
        ArmISA::MISCREG_TCR_EL1,
        ArmISA::MISCREG_TTBR0_EL1,
        ArmISA::MISCREG_TTBR1_EL1,
        ArmISA::MISCREG_SCTLR_EL1,
        ArmISA::MISCREG_VBAR_EL1,
        ArmISA::MISCREG_SP_EL0,
        ArmISA::MISCREG_SP_EL1,
        ArmISA::MISCREG_TPIDR_EL0,
        ArmISA::MISCREG_TPIDR_EL1,
        ArmISA::MISCREG_ELR_EL1,
        ArmISA::MISCREG_SPSR_EL1,
        ArmISA::MISCREG_ESR_EL1,
        ArmISA::MISCREG_FAR_EL1
    };

    for (const RegIndex idx : ordered_misc_regs) {
        auto it = snap.misc.find(static_cast<int>(idx));
        if (it == snap.misc.end()) {
            continue;
        }

        tc->setMiscReg(idx, it->second);
    }

    auto cpsr_it = snap.misc.find(static_cast<int>(ArmISA::MISCREG_CPSR));
    if (cpsr_it != snap.misc.end()) {
        tc->setMiscReg(ArmISA::MISCREG_CPSR, cpsr_it->second);
    }

    return true;
}

bool
isPstateAliasMisc(const RegIndex idx)
{
    return idx == ArmISA::MISCREG_CPSR ||
           idx == ArmISA::MISCREG_NZCV ||
           idx == ArmISA::MISCREG_DAIF ||
           idx == ArmISA::MISCREG_SPSEL;
}

bool
applyCanonicalPstate(ThreadContext *tc, const ThreadSnapshot &snap)
{
    auto cpsr_it = snap.misc.find(static_cast<int>(ArmISA::MISCREG_CPSR));
    if (cpsr_it == snap.misc.end()) {
        return true;
    }

    tc->setMiscReg(ArmISA::MISCREG_CPSR, cpsr_it->second);
    return true;
}

const RegClass *
findRegClassByName(const ThreadContext *tc, const std::string &class_name)
{
    const auto *isa = tc->getIsaPtr();
    for (const auto *reg_class : isa->regClasses()) {
        if (reg_class->type() == MiscRegClass) {
            continue;
        }
        if (class_name == reg_class->name()) {
            return reg_class;
        }
    }
    return nullptr;
}

bool
restoreNamedRegClass(ThreadContext *tc, const ThreadSnapshot &snap,
                     const char *class_name, std::string &error)
{
    const RegClass *reg_class = findRegClassByName(tc, class_name);
    if (reg_class == nullptr) {
        error = csprintf("missing local reg class '%s'", class_name);
        return false;
    }

    auto class_it = snap.regs.find(class_name);
    if (class_it == snap.regs.end()) {
        error = csprintf("snapshot missing reg class '%s'", class_name);
        return false;
    }

    for (const auto &id : *reg_class) {
        auto reg_it = class_it->second.find(id.index());
        if (reg_it == class_it->second.end()) {
            error = csprintf("snapshot missing %s[%d]", class_name, id.index());
            return false;
        }

        std::vector<uint8_t> reg_bytes;
        if (!hexToBytes(reg_it->second, reg_bytes) ||
            reg_bytes.size() != reg_class->regBytes()) {
            error = csprintf("bad hex for %s[%d]", class_name, id.index());
            return false;
        }

        tc->setReg(id, reg_bytes.data());
    }

    return true;
}

bool
verifyNamedRegClass(ThreadContext *tc, const ThreadSnapshot &snap,
                    const char *class_name, std::string &error)
{
    const RegClass *reg_class = findRegClassByName(tc, class_name);
    if (reg_class == nullptr) {
        error = csprintf("missing local reg class '%s'", class_name);
        return false;
    }

    auto class_it = snap.regs.find(class_name);
    if (class_it == snap.regs.end()) {
        error = csprintf("snapshot missing reg class '%s'", class_name);
        return false;
    }

    std::vector<uint8_t> reg_bytes(reg_class->regBytes());
    for (const auto &id : *reg_class) {
        auto reg_it = class_it->second.find(id.index());
        if (reg_it == class_it->second.end()) {
            error = csprintf("snapshot missing %s[%d]", class_name, id.index());
            return false;
        }

        tc->getReg(id, reg_bytes.data());
        const std::string got = bytesToHex(reg_bytes.data(), reg_bytes.size());
        if (got != reg_it->second) {
            error = csprintf("%s[%d] expected=%s got=%s",
                             class_name, id.index(),
                             reg_it->second.c_str(), got.c_str());
            return false;
        }
    }

    return true;
}

bool
verifyCriticalMiscRegs(ThreadContext *tc, const ThreadSnapshot &snap,
                       std::string &error)
{
    static const std::vector<RegIndex> critical_misc_regs = {
        ArmISA::MISCREG_CPSR,
        ArmISA::MISCREG_TCR_EL1,
        ArmISA::MISCREG_TTBR0_EL1,
        ArmISA::MISCREG_TTBR1_EL1,
        ArmISA::MISCREG_SCTLR_EL1,
        ArmISA::MISCREG_VBAR_EL1,
        ArmISA::MISCREG_SP_EL0,
        ArmISA::MISCREG_SP_EL1,
        ArmISA::MISCREG_ELR_EL1,
        ArmISA::MISCREG_SPSR_EL1,
        ArmISA::MISCREG_ESR_EL1,
        ArmISA::MISCREG_FAR_EL1
    };

    for (const RegIndex idx : critical_misc_regs) {
        auto it = snap.misc.find(static_cast<int>(idx));
        if (it == snap.misc.end()) {
            continue;
        }

        const uint64_t got = tc->readMiscRegNoEffect(idx);
        if (got != it->second) {
            if (idx == ArmISA::MISCREG_CPSR) {
                const auto exp_nzcv = snap.misc.find(static_cast<int>(ArmISA::MISCREG_NZCV));
                const auto exp_daif = snap.misc.find(static_cast<int>(ArmISA::MISCREG_DAIF));
                const auto exp_spsel = snap.misc.find(static_cast<int>(ArmISA::MISCREG_SPSEL));
                error = csprintf(
                    "cpsr expected=%#llx got=%#llx snapshot(nzcv=%#llx daif=%#llx spsel=%#llx) actual(nzcv=%#llx daif=%#llx spsel=%#llx)",
                    static_cast<unsigned long long>(it->second),
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(exp_nzcv == snap.misc.end() ? 0 : exp_nzcv->second),
                    static_cast<unsigned long long>(exp_daif == snap.misc.end() ? 0 : exp_daif->second),
                    static_cast<unsigned long long>(exp_spsel == snap.misc.end() ? 0 : exp_spsel->second),
                    static_cast<unsigned long long>(tc->readMiscRegNoEffect(ArmISA::MISCREG_NZCV)),
                    static_cast<unsigned long long>(tc->readMiscRegNoEffect(ArmISA::MISCREG_DAIF)),
                    static_cast<unsigned long long>(tc->readMiscRegNoEffect(ArmISA::MISCREG_SPSEL)));
            } else {
                error = csprintf("misc[%d] expected=%#llx got=%#llx",
                                 static_cast<int>(idx),
                                 static_cast<unsigned long long>(it->second),
                                 static_cast<unsigned long long>(got));
            }
            return false;
        }
    }

    return true;
}

} // anonymous namespace

bool
AtomicSimpleCPU::migrationTxCutoverFrozen()
{
    return migrationTxFrozenGlobal;
}

bool
AtomicSimpleCPU::commitTxSnapshotAfterBarrier()
{
    for (auto *cpu : migrationCpuRegistry) {
        if (cpu != nullptr && cpu->migrationEnabled() &&
            cpu->migrationTxRole() && cpu->migrationLeader()) {
            return cpu->publishTxSnapshotAfterBarrier();
        }
    }

    return false;
}


bool
AtomicSimpleCPU::publishTxSnapshotAfterBarrier()
{
    const std::string pending_path = pendingSnapshotPath(migration_state_file);
    const std::string final_path = migration_state_file;

    const uint64_t final_stamp = fileStamp(final_path);
    const uint64_t pending_stamp = fileStamp(pending_path);

    if (final_stamp != 0 && pending_stamp == 0) {
        DPRINTF(LiveMig,
                "LM_TX_PUBLISH_SKIP leader_cpu=%d tick=%llu file=%s reason=already_published\n",
                cpuId(), static_cast<unsigned long long>(curTick()),
                final_path.c_str());
        return true;
    }

    if (pending_stamp == 0) {
        DPRINTF(LiveMig,
                "LM_TX_PUBLISH_WAIT leader_cpu=%d tick=%llu pending=%s final=%s\n",
                cpuId(), static_cast<unsigned long long>(curTick()),
                pending_path.c_str(), final_path.c_str());
        return false;
    }

    std::remove(final_path.c_str());
    if (::rename(pending_path.c_str(), final_path.c_str()) != 0) {
        DPRINTF(LiveMig,
                "LM_TX_PUBLISH_FAIL leader_cpu=%d tick=%llu src=%s dst=%s err=%s\n",
                cpuId(), static_cast<unsigned long long>(curTick()),
                pending_path.c_str(), final_path.c_str(), std::strerror(errno));
        return false;
    }

    last_state_file_stamp = fileStamp(final_path);
    last_handled_state_stamp = 0;

    DPRINTF(LiveMig,
            "LM_TX_PUBLISH_DONE leader_cpu=%d tick=%llu file=%s stamp=%llu\n",
            cpuId(), static_cast<unsigned long long>(curTick()),
            final_path.c_str(),
            static_cast<unsigned long long>(last_state_file_stamp));
    return true;
}

void
AtomicSimpleCPU::notifyRxMemoryReady()
{
    migrationRxMemoryReadyGlobal = true;

    for (auto *cpu : migrationCpuRegistry) {
        if (cpu != nullptr && cpu->migrationEnabled() &&
            cpu->migrationRxRole() && cpu->migrationLeader()) {
            cpu->maybeActivateLoadedRxCpus();
            if (!migrationRxActivatedGlobal && !cpu->migrationPollEvent.scheduled()) {
                cpu->schedule(cpu->migrationPollEvent, curTick() + 1);
            }
            break;
        }
    }
}

void
AtomicSimpleCPU::freezeForMigrationCutover()
{
    if (migrationFrozenLocal) {
        return;
    }

    DPRINTF(LiveMig,
            "LM_TX_FREEZE cpu=%d threads=%u tick=%llu\n",
            cpuId(), numThreads,
            static_cast<unsigned long long>(curTick()));

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        ThreadContext *tc = threadContexts[tid];
        if (tc->status() == ThreadContext::Active) {
            suspendContext(tid);
        }
        threadInfo[tid]->stayAtPC = false;
        threadInfo[tid]->fetchOffset = 0;
    }

    activeThreads.clear();
    curStaticInst = nullptr;
    curMacroStaticInst = nullptr;
    _status = BaseSimpleCPU::Idle;

    if (tickEvent.scheduled()) {
        deschedule(tickEvent);
    }
    if (migrationPollEvent.scheduled()) {
        deschedule(migrationPollEvent);
    }

    migrationFrozenLocal = true;
}

void
AtomicSimpleCPU::maybeActivateLoadedRxCpus()
{
    if (!migrationRxStateLoadedGlobal || !migrationRxMemoryReadyGlobal ||
        migrationRxActivatedGlobal) {
        DPRINTF(LiveMig,
                "LM_RX_ACTIVATE_BLOCKED leader_cpu=%d tick=%llu state_loaded=%d memory_ready=%d activated=%d\n",
                cpuId(), static_cast<unsigned long long>(curTick()),
                migrationRxStateLoadedGlobal ? 1 : 0,
                migrationRxMemoryReadyGlobal ? 1 : 0,
                migrationRxActivatedGlobal ? 1 : 0);
        return;
    }

    std::vector<AtomicSimpleCPU *> cpus;
    cpus.reserve(migrationCpuRegistry.size());
    for (auto *cpu : migrationCpuRegistry) {
        if (cpu == nullptr || !cpu->migrationEnabled() || !cpu->migrationRxRole()) {
            continue;
        }
        cpus.push_back(cpu);
    }

    std::sort(cpus.begin(), cpus.end(),
              [](const AtomicSimpleCPU *lhs, const AtomicSimpleCPU *rhs) {
                  return lhs->cpuId() < rhs->cpuId();
              });

    if (cpus.empty()) {
        return;
    }

    DPRINTF(LiveMig,
            "LM_RX_ACTIVATE_START cpus=%llu tick=%llu\n",
            (unsigned long long)cpus.size(),
            static_cast<unsigned long long>(curTick()));

    if (!cpus.empty() && cpus.front()->system != nullptr) {
        DPRINTF(LiveMig,
                "LM_RX_CACHE_INV_BEGIN leader_cpu=%d tick=%llu\n",
                cpus.front()->cpuId(),
                static_cast<unsigned long long>(curTick()));
        cpus.front()->system->memInvalidate();
        DPRINTF(LiveMig,
                "LM_RX_CACHE_INV_DONE leader_cpu=%d tick=%llu\n",
                cpus.front()->cpuId(),
                static_cast<unsigned long long>(curTick()));
    }

    for (auto *cpu : cpus) {
        DPRINTF(LiveMig,
                "LM_RX_TLB_FLUSH_BEGIN cpu=%d tick=%llu\n",
                cpu->cpuId(),
                static_cast<unsigned long long>(curTick()));
        cpu->flushTLBs();
        DPRINTF(LiveMig,
                "LM_RX_TLB_FLUSH_DONE cpu=%d tick=%llu\n",
                cpu->cpuId(),
                static_cast<unsigned long long>(curTick()));
    }

    for (auto *cpu : cpus) {
        for (ThreadID tid = 0; tid < cpu->numThreads; ++tid) {
            ThreadContext *tc = cpu->threadContexts[tid];
            ThreadContext::Status desired = ThreadContext::Suspended;
            if (tid < cpu->pendingRxActivationStatus.size()) {
                desired = cpu->pendingRxActivationStatus[tid];
            }

            DPRINTF(LiveMig,
                    "LM_RX_ACTIVATE_THREAD cpu=%d tid=%u desired=%s before=%s\n",
                    cpu->cpuId(), tid, statusName(desired), statusName(tc->status()));

            switch (desired) {
              case ThreadContext::Active:
                cpu->activateContext(tid);
                migrationTickTraceBudget[cpu->cpuId()] = WakeTraceBudget;
                if (!cpu->tickEvent.scheduled()) {
                    cpu->schedule(cpu->tickEvent, cpu->clockEdge(Cycles(0)));
                }
                break;
              case ThreadContext::Suspended:
                tc->suspend();
                break;
              case ThreadContext::Halted:
              case ThreadContext::Halting:
                tc->halt();
                break;
              default:
                tc->suspend();
                break;
            }
        }

        cpu->migrationFrozenLocal = false;
    }

    migrationRxActivatedGlobal = true;

    for (auto *cpu : cpus) {
        if (cpu->migrationPollEvent.scheduled()) {
            cpu->deschedule(cpu->migrationPollEvent);
        }
    }

    DPRINTF(LiveMig,
            "LM_RX_ACTIVATE_DONE cpus=%llu tick=%llu\n",
            (unsigned long long)cpus.size(),
            static_cast<unsigned long long>(curTick()));
}

void
AtomicSimpleCPU::init()
{
    BaseSimpleCPU::init();

    int cid = threadContexts[0]->contextId();
    ifetch_req->setContext(cid);
    data_read_req->setContext(cid);
    data_write_req->setContext(cid);
    data_amo_req->setContext(cid);
}

AtomicSimpleCPU::AtomicSimpleCPU(const BaseAtomicSimpleCPUParams &p)
    : BaseSimpleCPU(p),
      tickEvent([this]{ tick(); }, "AtomicSimpleCPU tick",
                false, Event::CPU_Tick_Pri),
      migrationPollEvent([this]{ processMigrationPoll(); },
                         "AtomicSimpleCPU migration poll",
                         false, Event::Progress_Event_Pri),
      width(p.width),
      locked(false),
      simulate_data_stalls(p.simulate_data_stalls),
      simulate_inst_stalls(p.simulate_inst_stalls),
      migration_role(normalizeMigrationRole(p.migration_role)),
      migration_trigger_file(p.migration_trigger_file),
      migration_state_file(p.migration_state_file),
      migration_poll_interval(p.migration_poll_interval),
      migration_start_suspended(p.migration_start_suspended),
      last_trigger_file_stamp(0),
      last_state_file_stamp(0),
      last_ready_file_stamp(0),
      last_handled_trigger_stamp(0),
      last_handled_state_stamp(0),
      icachePort(name() + ".icache_port"),
      dcachePort(name() + ".dcache_port", this),
      dcache_access(false),
      dcache_latency(0),
      ppCommit(nullptr)
{
    _status = Idle;
    ifetch_req = std::make_shared<Request>();
    data_read_req = std::make_shared<Request>();
    data_write_req = std::make_shared<Request>();
    data_amo_req = std::make_shared<Request>();
    migrationCpuRegistry.push_back(this);
}

AtomicSimpleCPU::~AtomicSimpleCPU()
{
    if (tickEvent.scheduled()) {
        deschedule(tickEvent);
    }
    if (migrationPollEvent.scheduled()) {
        deschedule(migrationPollEvent);
    }

    auto it = std::find(migrationCpuRegistry.begin(), migrationCpuRegistry.end(),
                        this);
    if (it != migrationCpuRegistry.end()) {
        migrationCpuRegistry.erase(it);
    }
}

void
AtomicSimpleCPU::startup()
{
    BaseCPU::startup();

    pendingRxActivationStatus.assign(numThreads, ThreadContext::Suspended);

    if (migrationLeader()) {
        if (migrationTxRole()) {
            migrationTxFrozenGlobal = false;
        }
        if (migrationRxRole()) {
            /*
             * SimpleMemory may observe an already-written barrier during init()
             * before CPU startup() runs on a late-joining receiver. Preserve
             * that memory-ready evidence across startup so RX can still wake
             * after it loads the published snapshot.
             */
            migrationRxStateLoadedGlobal = false;
            migrationRxActivatedGlobal = false;
        }
    }

    if (migration_start_suspended) {
        DPRINTF(LiveMig,
                "LM_RX_START_SUSPEND cpu=%d threads=%u tick=%llu\n",
                cpuId(), numThreads,
                static_cast<unsigned long long>(curTick()));

        for (ThreadID tid = 0; tid < numThreads; ++tid) {
            threadContexts[tid]->suspend();
            threadInfo[tid]->stayAtPC = false;
            threadInfo[tid]->fetchOffset = 0;
        }

        activeThreads.clear();
        curStaticInst = nullptr;
        curMacroStaticInst = nullptr;
        _status = BaseSimpleCPU::Idle;

        if (tickEvent.scheduled()) {
            deschedule(tickEvent);
        }
    }

    if (migrationEnabled() && migrationLeader()) {
        last_trigger_file_stamp = fileStamp(migration_trigger_file);
        last_handled_trigger_stamp = last_trigger_file_stamp;

        if (migrationTxRole()) {
            std::remove(migration_state_file.c_str());
            std::remove(pendingSnapshotPath(migration_state_file).c_str());
            std::remove(tmpSnapshotPath(migration_state_file).c_str());
            std::remove(readyManifestPath(migration_state_file).c_str());
            std::remove(tmpReadyManifestPath(migration_state_file).c_str());
            last_state_file_stamp = 0;
            last_ready_file_stamp = 0;
            last_handled_state_stamp = 0;

            DPRINTF(LiveMig,
                    "LM_TX_CLEAN_START leader_cpu=%d state=%s pending=%s ready=%s tick=%llu\n",
                    cpuId(), migration_state_file.c_str(),
                    pendingSnapshotPath(migration_state_file).c_str(),
                    readyManifestPath(migration_state_file).c_str(),
                    static_cast<unsigned long long>(curTick()));
        } else {
            /*
             * RX must be able to join late. Do not consider the state file
             * loadable until TX publishes the matching ready manifest after
             * the memory log barrier/fsync step.
             */
            last_state_file_stamp = 0;
            last_ready_file_stamp = 0;
            last_handled_state_stamp = 0;

            DPRINTF(LiveMig,
                    "LM_RX_ARM_FOR_READY leader_cpu=%d state=%s ready=%s tick=%llu\n",
                    cpuId(), migration_state_file.c_str(),
                    readyManifestPath(migration_state_file).c_str(),
                    static_cast<unsigned long long>(curTick()));
        }

        DPRINTF(LiveMig,
                "LM_POLL_START role=%s leader_cpu=%d trigger=%s state=%s "
                "interval=%llu\n",
                migration_role.c_str(), cpuId(),
                migration_trigger_file.c_str(),
                migration_state_file.c_str(),
                static_cast<unsigned long long>(migration_poll_interval));

        if (migrationRxRole()) {
            if (!migrationPollEvent.scheduled()) {
                schedule(migrationPollEvent, curTick() + 1);
            }
        } else {
            scheduleMigrationPoll();
        }
    }
}

bool
AtomicSimpleCPU::migrationEnabled() const
{
    if (migration_role == "tx") {
        return !migration_trigger_file.empty() && !migration_state_file.empty();
    }
    if (migration_role == "rx") {
        return !migration_state_file.empty();
    }
    return false;
}

bool
AtomicSimpleCPU::migrationTxRole() const
{
    return migration_role == "tx";
}

bool
AtomicSimpleCPU::migrationRxRole() const
{
    return migration_role == "rx";
}

std::vector<AtomicSimpleCPU *>
AtomicSimpleCPU::migrationCpuList() const
{
    std::vector<AtomicSimpleCPU *> cpus;
    cpus.reserve(migrationCpuRegistry.size());

    for (auto *cpu : migrationCpuRegistry) {
        if (cpu == nullptr || !cpu->migrationEnabled()) {
            continue;
        }
        if (cpu->migration_role != migration_role) {
            continue;
        }
        cpus.push_back(cpu);
    }

    std::sort(cpus.begin(), cpus.end(),
              [](const AtomicSimpleCPU *lhs, const AtomicSimpleCPU *rhs) {
                  return lhs->cpuId() < rhs->cpuId();
              });
    return cpus;
}

bool
AtomicSimpleCPU::migrationLeader() const
{
    auto cpus = migrationCpuList();
    return !cpus.empty() && cpus.front() == this;
}

void
AtomicSimpleCPU::scheduleMigrationPoll()
{
    if (!migrationEnabled() || !migrationLeader() || switchedOut() ||
        migrationFrozenLocal) {
        return;
    }

    if (migrationTxRole() && migrationTxFrozenGlobal) {
        return;
    }

    if (migrationRxRole() && migrationRxActivatedGlobal) {
        return;
    }

    Tick delta = std::max<Tick>(1, migration_poll_interval);
    if (migrationRxRole() && migrationRxStateLoadedGlobal &&
        migrationRxMemoryReadyGlobal && !migrationRxActivatedGlobal) {
        delta = 1;
    }

    if (!migrationPollEvent.scheduled()) {
        schedule(migrationPollEvent, curTick() + delta);
    }
}

bool
AtomicSimpleCPU::migrationSafePoint() const
{
    if (locked) {
        return false;
    }

    if (curStaticInst && curStaticInst->isDelayedCommit()) {
        return false;
    }

    if (_status != BaseSimpleCPU::Running && _status != BaseSimpleCPU::Idle) {
        return false;
    }

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (threadInfo[tid]->thread->pcState().microPC() != 0) {
            return false;
        }
        if (threadInfo[tid]->stayAtPC) {
            return false;
        }
    }

    return true;
}


void
AtomicSimpleCPU::processMigrationPoll()
{
    if (!migrationEnabled() || !migrationLeader() || switchedOut() ||
        migrationFrozenLocal) {
        return;
    }

    if (migrationRxRole()) {
        this->maybeActivateLoadedRxCpus();
    }

    if (migrationTxRole()) {
        const uint64_t trigger_stamp = fileStamp(migration_trigger_file);
        if (trigger_stamp != 0 && trigger_stamp != last_trigger_file_stamp) {
            DPRINTF(LiveMig,
                    "LM_TX_TRIGGER leader_cpu=%d tick=%llu stamp=%llu file=%s\n",
                    cpuId(), static_cast<unsigned long long>(curTick()),
                    static_cast<unsigned long long>(trigger_stamp),
                    migration_trigger_file.c_str());
            last_trigger_file_stamp = trigger_stamp;
        }

        if (trigger_stamp != 0 && trigger_stamp > last_handled_trigger_stamp) {
            if (txDumpAllCpuState()) {
                last_handled_trigger_stamp = trigger_stamp;
            }
        }
    }

    if (migrationRxRole()) {
        const uint64_t state_stamp = fileStamp(migration_state_file);
        if (state_stamp != 0 && state_stamp != last_state_file_stamp) {
            DPRINTF(LiveMig,
                    "LM_RX_DETECT leader_cpu=%d tick=%llu stamp=%llu file=%s\n",
                    cpuId(), static_cast<unsigned long long>(curTick()),
                    static_cast<unsigned long long>(state_stamp),
                    migration_state_file.c_str());
            last_state_file_stamp = state_stamp;
        }

        if (state_stamp != 0 && state_stamp > last_handled_state_stamp) {
            if (rxLoadAllCpuState()) {
                last_handled_state_stamp = state_stamp;
            }
        }
    }

    scheduleMigrationPoll();
}


bool
AtomicSimpleCPU::txDumpAllCpuState()
{
    auto cpus = migrationCpuList();
    if (cpus.empty()) {
        return false;
    }

    std::map<std::pair<int, int>, ThreadContext::Status> desired_statuses;

    for (auto *cpu : cpus) {
        if (!cpu->migrationSafePoint()) {
            const bool delayed = cpu->curStaticInst &&
                                 cpu->curStaticInst->isDelayedCommit();
            DPRINTF(LiveMig,
                    "LM_TX_PENDING leader_cpu=%d blocked_cpu=%d status=%d locked=%d delayed=%d upc=%llu stay=%d tick=%llu\n",
                    cpuId(), cpu->cpuId(), static_cast<int>(cpu->_status),
                    cpu->locked ? 1 : 0, delayed ? 1 : 0,
                    static_cast<unsigned long long>(
                        cpu->threadInfo[0]->thread->pcState().microPC()),
                    cpu->threadInfo[0]->stayAtPC ? 1 : 0,
                    static_cast<unsigned long long>(curTick()));
            return false;
        }

        for (ThreadID tid = 0; tid < cpu->numThreads; ++tid) {
            desired_statuses[{cpu->cpuId(), static_cast<int>(tid)}] =
                cpu->threadContexts[tid]->status();
        }
    }

    for (auto *cpu : cpus) {
        cpu->freezeForMigrationCutover();
    }
    migrationTxFrozenGlobal = true;

    DPRINTF(LiveMig,
            "LM_TX_FROZEN leader_cpu=%d cpus=%llu tick=%llu\n",
            cpuId(), (unsigned long long)cpus.size(),
            static_cast<unsigned long long>(curTick()));

    if (system != nullptr) {
        DPRINTF(LiveMig,
                "LM_TX_CACHE_WB_BEGIN leader_cpu=%d tick=%llu\n",
                cpuId(), static_cast<unsigned long long>(curTick()));
        system->memWriteback();
        DPRINTF(LiveMig,
                "LM_TX_CACHE_WB_DONE leader_cpu=%d tick=%llu\n",
                cpuId(), static_cast<unsigned long long>(curTick()));
        DPRINTF(LiveMig,
                "LM_TX_CACHE_INV_BEGIN leader_cpu=%d tick=%llu\n",
                cpuId(), static_cast<unsigned long long>(curTick()));
        system->memInvalidate();
        DPRINTF(LiveMig,
                "LM_TX_CACHE_INV_DONE leader_cpu=%d tick=%llu\n",
                cpuId(), static_cast<unsigned long long>(curTick()));
    }

    const std::string tmp_path = tmpSnapshotPath(migration_state_file);
    const std::string pending_path = pendingSnapshotPath(migration_state_file);
    std::ofstream os(tmp_path.c_str(), std::ios::out | std::ios::trunc);
    if (!os.is_open()) {
        DPRINTF(LiveMig,
                "LM_TX_OPEN_FAIL leader_cpu=%d file=%s err=%s\n",
                cpuId(), tmp_path.c_str(), std::strerror(errno));
        return false;
    }

    os << "LMCPU 1\n";
    os << "META tick " << curTick() << " num_cpus " << cpus.size() << "\n";

    for (auto *cpu : cpus) {
        os << "CPU " << cpu->cpuId() << " num_threads " << cpu->numThreads
           << "\n";

        for (ThreadID tid = 0; tid < cpu->numThreads; ++tid) {
            ThreadContext *tc = cpu->threadContexts[tid];
            const auto &pc = tc->pcState();
            const auto desired_it =
                desired_statuses.find({cpu->cpuId(), static_cast<int>(tid)});
            const int desired_status =
                desired_it == desired_statuses.end() ?
                static_cast<int>(ThreadContext::Suspended) :
                static_cast<int>(desired_it->second);
            os << "THREAD"
               << " cpu " << cpu->cpuId()
               << " tid " << tid
               << " status " << desired_status
               << " context " << tc->contextId()
               << " thread " << tc->threadId()
               << " pc " << hexValue(pc.instAddr())
               << " upc " << pc.microPC()
               << " scfail " << tc->readStCondFailures()
               << " locked " << (cpu->locked ? 1 : 0)
               << " stayatpc " << 0
               << "\n";

            const auto *isa = tc->getIsaPtr();
            uint64_t thread_hash = FnvOffsetBasis;
            for (const auto *reg_class : isa->regClasses()) {
                if (reg_class->type() == MiscRegClass) {
                    continue;
                }

                const size_t iter_regs = regClassIterCount(reg_class);
                if (iter_regs == 0) {
                    DPRINTF(LiveMig,
                            "LM_TX_EMPTY_CLASS cpu=%d tid=%u class=%s\n",
                            cpu->cpuId(), tid, reg_class->name());
                    continue;
                }

                uint64_t class_hash = FnvOffsetBasis;
                std::vector<uint8_t> reg_bytes(reg_class->regBytes());
                for (const auto &id : *reg_class) {
                    tc->getReg(id, reg_bytes.data());
                    os << "REG " << reg_class->name() << " " << id.index()
                       << " " << bytesToHex(reg_bytes.data(), reg_bytes.size())
                       << "\n";
                    class_hash = fnv1aUpdate(class_hash, reg_bytes.data(), reg_bytes.size());
                }
                os << "REGHASH " << reg_class->name()
                   << " regs " << iter_regs
                   << " bytes " << (iter_regs * reg_class->regBytes())
                   << " hash " << hexValue(class_hash) << "\n";
                thread_hash = fnv1aUpdate(thread_hash,
                    reinterpret_cast<const uint8_t *>(&class_hash), sizeof(class_hash));
            }

            const size_t misc_count = isa->regClasses().at(MiscRegClass)->numRegs();
            uint64_t misc_hash = FnvOffsetBasis;
            for (size_t i = 0; i < misc_count; ++i) {
                const RegVal value = tc->readMiscRegNoEffect(i);
                os << "MISC " << i << " " << hexValue(value) << "\n";
                misc_hash = fnv1aUpdate(misc_hash,
                    reinterpret_cast<const uint8_t *>(&value), sizeof(value));
            }
            os << "MISCHASH regs " << misc_count
               << " bytes " << sizeof(RegVal)
               << " hash " << hexValue(misc_hash) << "\n";
            thread_hash = fnv1aUpdate(thread_hash,
                reinterpret_cast<const uint8_t *>(&misc_hash), sizeof(misc_hash));
            os << "THREADHASH hash " << hexValue(thread_hash) << "\n";
            os << "ENDTHREAD\n";
        }
    }

    os << "END\n";
    os.flush();
    os.close();

    if (!os) {
        DPRINTF(LiveMig,
                "LM_TX_WRITE_FAIL leader_cpu=%d file=%s\n",
                cpuId(), tmp_path.c_str());
        return false;
    }

    std::remove(pending_path.c_str());
    if (::rename(tmp_path.c_str(), pending_path.c_str()) != 0) {
        DPRINTF(LiveMig,
                "LM_TX_STAGE_FAIL leader_cpu=%d src=%s dst=%s err=%s\n",
                cpuId(), tmp_path.c_str(), pending_path.c_str(),
                std::strerror(errno));
        return false;
    }

    DPRINTF(LiveMig,
            "LM_TX_DUMP_STAGED leader_cpu=%d tick=%llu pending=%s final=%s cpus=%llu\n",
            cpuId(), static_cast<unsigned long long>(curTick()),
            pending_path.c_str(), migration_state_file.c_str(),
            (unsigned long long)cpus.size());

    for (auto *cpu : cpus) {
        cpu->logMigrationStateSummary("TX_DUMP");
    }

    return true;
}

bool
AtomicSimpleCPU::rxLoadAllCpuState()
{
    auto cpus = migrationCpuList();
    if (cpus.empty()) {
        return false;
    }

    for (auto *cpu : cpus) {
        for (ThreadID tid = 0; tid < cpu->numThreads; ++tid) {
            const auto st = cpu->threadInfo[tid]->thread->status();
            if (st == ThreadContext::Active) {
                DPRINTF(LiveMig,
                        "LM_RX_WAIT_SUSPENDED leader_cpu=%d cpu=%d tid=%u "
                        "status=%s\n",
                        cpuId(), cpu->cpuId(), tid, statusName(st));
                return false;
            }
        }
    }

    SnapshotMap snapshots;
    Tick snapshot_tick = 0;
    size_t file_cpu_count = 0;
    std::string error;
    if (!readSnapshotFile(migration_state_file, snapshots, snapshot_tick,
                          file_cpu_count, error)) {
        DPRINTF(LiveMig,
                "LM_RX_PARSE_FAIL leader_cpu=%d file=%s err=%s\n",
                cpuId(), migration_state_file.c_str(), error.c_str());
        return false;
    }

    if (file_cpu_count != cpus.size()) {
        DPRINTF(LiveMig,
                "LM_RX_COUNT_MISMATCH leader_cpu=%d file_cpus=%llu local_cpus=%llu\n",
                cpuId(),
                (unsigned long long)file_cpu_count,
                (unsigned long long)cpus.size());
        return false;
    }

    for (auto *cpu : cpus) {
        cpu->activeThreads.clear();
        cpu->curStaticInst = nullptr;
        cpu->curMacroStaticInst = nullptr;
        cpu->locked = false;
        cpu->_status = BaseSimpleCPU::Idle;
        if (cpu->tickEvent.scheduled()) {
            cpu->deschedule(cpu->tickEvent);
        }
    }

    std::map<std::pair<int, int>, ThreadContext::Status> desired_statuses;

    for (auto *cpu : cpus) {
        for (ThreadID tid = 0; tid < cpu->numThreads; ++tid) {
            auto it = snapshots.find({cpu->cpuId(), static_cast<int>(tid)});
            if (it == snapshots.end()) {
                DPRINTF(LiveMig,
                        "LM_RX_MISSING_THREAD leader_cpu=%d cpu=%d tid=%u\n",
                        cpuId(), cpu->cpuId(), tid);
                return false;
            }

            const ThreadSnapshot &snap = it->second;
            ThreadContext *tc = cpu->threadContexts[tid];

            if (snap.contextId != tc->contextId() ||
                snap.threadId != tc->threadId()) {
                DPRINTF(LiveMig,
                        "LM_RX_ID_NOTE leader_cpu=%d cpu=%d tid=%u "
                        "file_ctx=%d local_ctx=%d file_tid=%d local_tid=%d\n",
                        cpuId(), cpu->cpuId(), tid,
                        snap.contextId, tc->contextId(),
                        snap.threadId, tc->threadId());
            }

            if (snap.upc != 0 || snap.locked != 0 || snap.stayAtPc != 0) {
                DPRINTF(LiveMig,
                        "LM_RX_UNSAFE_SNAPSHOT leader_cpu=%d cpu=%d tid=%u "
                        "pc=%#llx upc=%llu locked=%d stay=%d\n",
                        cpuId(), cpu->cpuId(), tid,
                        static_cast<unsigned long long>(snap.pc),
                        static_cast<unsigned long long>(snap.upc),
                        snap.locked, snap.stayAtPc);
                return false;
            }

            const auto *isa = tc->getIsaPtr();
            for (const auto *reg_class : isa->regClasses()) {
                if (reg_class->type() == MiscRegClass) {
                    continue;
                }

                if (std::string(reg_class->name()) == "condition_code") {
                    // Restore the ARM CC register file explicitly later.
                    // In SimpleThread/AtomicSimpleCPU the condition-code
                    // registers live in a dedicated ccRegs[] array, and they
                    // are not reconstructed from CPSR by setMiscReg().
                    // Delaying them until after canonical CPSR application
                    // keeps misc/PSTATE stable while still making the RX
                    // condition_code hash identical to TX.
                    continue;
                }

                const size_t local_regs = regClassIterCount(reg_class);
                auto class_it = snap.regs.find(reg_class->name());
                if (class_it == snap.regs.end()) {
                    if (local_regs == 0) {
                        DPRINTF(LiveMig,
                                "LM_RX_SKIP_EMPTY_CLASS leader_cpu=%d cpu=%d tid=%u class=%s\n",
                                cpuId(), cpu->cpuId(), tid, reg_class->name());
                        continue;
                    }

                    DPRINTF(LiveMig,
                            "LM_RX_MISSING_CLASS leader_cpu=%d cpu=%d tid=%u class=%s\n",
                            cpuId(), cpu->cpuId(), tid, reg_class->name());
                    return false;
                }

                if (class_it->second.size() != local_regs) {
                    DPRINTF(LiveMig,
                            "LM_RX_CLASS_SIZE_MISMATCH leader_cpu=%d cpu=%d tid=%u "
                            "class=%s file_regs=%llu local_regs=%llu\n",
                            cpuId(), cpu->cpuId(), tid, reg_class->name(),
                            (unsigned long long)class_it->second.size(),
                            (unsigned long long)local_regs);
                    return false;
                }

                for (const auto &id : *reg_class) {
                    auto reg_it = class_it->second.find(id.index());
                    if (reg_it == class_it->second.end()) {
                        DPRINTF(LiveMig,
                                "LM_RX_MISSING_REG leader_cpu=%d cpu=%d tid=%u class=%s idx=%d\n",
                                cpuId(), cpu->cpuId(), tid, reg_class->name(),
                                id.index());
                        return false;
                    }

                    std::vector<uint8_t> reg_bytes;
                    if (!hexToBytes(reg_it->second, reg_bytes) ||
                        reg_bytes.size() != reg_class->regBytes()) {
                        DPRINTF(LiveMig,
                                "LM_RX_BAD_REG_HEX leader_cpu=%d cpu=%d tid=%u class=%s idx=%d\n",
                                cpuId(), cpu->cpuId(), tid, reg_class->name(),
                                id.index());
                        return false;
                    }

                    tc->setReg(id, reg_bytes.data());
                }
            }

            const size_t misc_count = isa->regClasses().at(MiscRegClass)->numRegs();
            if (snap.misc.size() != misc_count) {
                DPRINTF(LiveMig,
                        "LM_RX_MISC_SIZE_MISMATCH leader_cpu=%d cpu=%d tid=%u file_misc=%llu local_misc=%llu\n",
                        cpuId(), cpu->cpuId(), tid,
                        (unsigned long long)snap.misc.size(),
                        (unsigned long long)misc_count);
                return false;
            }

            for (size_t i = 0; i < misc_count; ++i) {
                auto misc_it = snap.misc.find(i);
                if (misc_it == snap.misc.end()) {
                    DPRINTF(LiveMig,
                            "LM_RX_MISSING_MISC leader_cpu=%d cpu=%d tid=%u idx=%llu\n",
                            cpuId(), cpu->cpuId(), tid,
                            (unsigned long long)i);
                    return false;
                }
                if (isPstateAliasMisc(static_cast<RegIndex>(i))) {
                    continue;
                }
                tc->setMiscRegNoEffect(i, misc_it->second);
            }

            if (!applyArmMiscSideEffects(tc, snap)) {
                DPRINTF(LiveMig,
                        "LM_RX_MISC_APPLY_FAIL leader_cpu=%d cpu=%d tid=%u\n",
                        cpuId(), cpu->cpuId(), tid);
                return false;
            }

            std::string reg_fix_error;
            if (!restoreNamedRegClass(tc, snap, "integer", reg_fix_error)) {
                DPRINTF(LiveMig,
                        "LM_RX_RESTORE_FIX_FAIL leader_cpu=%d cpu=%d tid=%u err=%s\n",
                        cpuId(), cpu->cpuId(), tid, reg_fix_error.c_str());
                return false;
            }

            if (!applyCanonicalPstate(tc, snap)) {
                DPRINTF(LiveMig,
                        "LM_RX_PSTATE_REAPPLY_FAIL leader_cpu=%d cpu=%d tid=%u\n",
                        cpuId(), cpu->cpuId(), tid);
                return false;
            }

            // condition_code is a separate architectural register file on
            // SimpleThread (ccRegs[]). It must be restored explicitly after
            // canonical CPSR/misc application; otherwise the CPU runs with
            // correct CPSR but stale ccRegs and TX/RX hashes diverge.
            std::string cc_fix_error;
            if (!restoreNamedRegClass(tc, snap, "condition_code", cc_fix_error)) {
                DPRINTF(LiveMig,
                        "LM_RX_RESTORE_CC_FAIL leader_cpu=%d cpu=%d tid=%u err=%s\n",
                        cpuId(), cpu->cpuId(), tid, cc_fix_error.c_str());
                return false;
            }

            tc->setStCondFailures(snap.scFailures);
            tc->pcState(snap.pc);

            std::string verify_error;
            if (tc->pcState().instAddr() != snap.pc ||
                tc->pcState().microPC() != snap.upc ||
                !verifyNamedRegClass(tc, snap, "integer", verify_error) ||
                !verifyNamedRegClass(tc, snap, "condition_code", verify_error) ||
                !verifyCriticalMiscRegs(tc, snap, verify_error)) {
                if (verify_error.empty()) {
                    verify_error = csprintf("pc expected=%#llx/%#llx got=%#llx/%#llx",
                                            (unsigned long long)snap.pc,
                                            (unsigned long long)snap.upc,
                                            (unsigned long long)tc->pcState().instAddr(),
                                            (unsigned long long)tc->pcState().microPC());
                }
                DPRINTF(LiveMig,
                        "LM_RX_VERIFY_FAIL leader_cpu=%d cpu=%d tid=%u err=%s\n",
                        cpuId(), cpu->cpuId(), tid, verify_error.c_str());
                return false;
            }

            DPRINTF(LiveMig,
                    "LM_RX_CTRL_RESTORED leader_cpu=%d cpu=%d tid=%u pc=%#llx sctlr_el1=%#llx tcr_el1=%#llx ttbr0_el1=%#llx ttbr1_el1=%#llx vbar_el1=%#llx\n",
                    cpuId(), cpu->cpuId(), tid,
                    (unsigned long long)snap.pc,
                    (unsigned long long)tc->readMiscRegNoEffect(ArmISA::MISCREG_SCTLR_EL1),
                    (unsigned long long)tc->readMiscRegNoEffect(ArmISA::MISCREG_TCR_EL1),
                    (unsigned long long)tc->readMiscRegNoEffect(ArmISA::MISCREG_TTBR0_EL1),
                    (unsigned long long)tc->readMiscRegNoEffect(ArmISA::MISCREG_TTBR1_EL1),
                    (unsigned long long)tc->readMiscRegNoEffect(ArmISA::MISCREG_VBAR_EL1));

            ThreadContext::Status desired =
                static_cast<ThreadContext::Status>(snap.status);
            if (desired == ThreadContext::Halting) {
                desired = ThreadContext::Halted;
            }
            if (desired != ThreadContext::Active &&
                desired != ThreadContext::Suspended &&
                desired != ThreadContext::Halted) {
                DPRINTF(LiveMig,
                        "LM_RX_BAD_STATUS leader_cpu=%d cpu=%d tid=%u status=%d\n",
                        cpuId(), cpu->cpuId(), tid, snap.status);
                return false;
            }

            desired_statuses[{cpu->cpuId(), static_cast<int>(tid)}] = desired;
            tc->getDecoderPtr()->reset();
            cpu->threadInfo[tid]->fetchOffset = 0;
            cpu->threadInfo[tid]->stayAtPC = false;
        }
    }

    DPRINTF(LiveMig,
            "LM_RX_LOAD_DONE leader_cpu=%d snapshot_tick=%llu file=%s cpus=%llu\n",
            cpuId(), static_cast<unsigned long long>(snapshot_tick),
            migration_state_file.c_str(),
            (unsigned long long)cpus.size());

    for (auto *cpu : cpus) {
        cpu->logMigrationStateSummary("RX_LOAD");
    }
    {
        std::ofstream hos(migration_state_file.c_str(), std::ios::out | std::ios::app);
        if (hos.is_open()) {
            hos << "VERIFY tick " << curTick() << "\n";
            for (auto *cpu : cpus) {
                for (ThreadID tid = 0; tid < cpu->numThreads; ++tid) {
                    const ThreadContext *vtc = cpu->threadContexts[tid];
                    const auto *visa = vtc->getIsaPtr();
                    uint64_t thread_hash = FnvOffsetBasis;
                    for (const auto *reg_class : visa->regClasses()) {
                        if (reg_class->type() == MiscRegClass) {
                            continue;
                        }
                        const size_t iter_regs = regClassIterCount(reg_class);
                        if (iter_regs == 0) {
                            continue;
                        }
                        uint64_t class_hash = FnvOffsetBasis;
                        std::vector<uint8_t> reg_bytes(reg_class->regBytes());
                        for (const auto &id : *reg_class) {
                            vtc->getReg(id, reg_bytes.data());
                            class_hash = fnv1aUpdate(class_hash, reg_bytes.data(), reg_bytes.size());
                        }
                        hos << "VERIFY_REGHASH cpu " << cpu->cpuId()
                            << " tid " << tid
                            << " class " << reg_class->name()
                            << " regs " << iter_regs
                            << " bytes " << (iter_regs * reg_class->regBytes())
                            << " hash " << hexValue(class_hash) << "\n";
                        thread_hash = fnv1aUpdate(thread_hash,
                            reinterpret_cast<const uint8_t *>(&class_hash), sizeof(class_hash));
                    }
                    uint64_t misc_hash = FnvOffsetBasis;
                    const size_t misc_count = visa->regClasses().at(MiscRegClass)->numRegs();
                    for (size_t i = 0; i < misc_count; ++i) {
                        const RegVal value = vtc->readMiscRegNoEffect(i);
                        misc_hash = fnv1aUpdate(misc_hash,
                            reinterpret_cast<const uint8_t *>(&value), sizeof(value));
                    }
                    hos << "VERIFY_MISCHASH cpu " << cpu->cpuId()
                        << " tid " << tid
                        << " regs " << misc_count
                        << " bytes " << sizeof(RegVal)
                        << " hash " << hexValue(misc_hash) << "\n";
                    thread_hash = fnv1aUpdate(thread_hash,
                        reinterpret_cast<const uint8_t *>(&misc_hash), sizeof(misc_hash));
                    hos << "VERIFY_THREADHASH cpu " << cpu->cpuId()
                        << " tid " << tid
                        << " hash " << hexValue(thread_hash) << "\n";
                }
            }
            hos.flush();
            hos.close();
            last_state_file_stamp = fileStamp(migration_state_file);
            last_handled_state_stamp = last_state_file_stamp;
        }
    }

    DPRINTF(LiveMig,
            "LM_RX_HOLD_START leader_cpu=%d cpus=%llu\n",
            cpuId(), (unsigned long long)cpus.size());

    for (auto *cpu : cpus) {
        cpu->pendingRxActivationStatus.assign(cpu->numThreads,
                                              ThreadContext::Suspended);

        for (ThreadID tid = 0; tid < cpu->numThreads; ++tid) {
            const ThreadSnapshot &snap =
                snapshots[{cpu->cpuId(), static_cast<int>(tid)}];
            const auto key = std::make_pair(cpu->cpuId(), static_cast<int>(tid));
            auto ds_it = desired_statuses.find(key);
            if (ds_it == desired_statuses.end()) {
                DPRINTF(LiveMig,
                        "LM_RX_MISSING_DESIRED leader_cpu=%d cpu=%d tid=%u\n",
                        cpuId(), cpu->cpuId(), tid);
                return false;
            }

            ThreadContext::Status desired = ds_it->second;
            ThreadContext *tc = cpu->threadContexts[tid];
            cpu->pendingRxActivationStatus[tid] = desired;

            if (desired == ThreadContext::Halted) {
                tc->halt();
            } else {
                tc->suspend();
            }

            DPRINTF(LiveMig,
                    "LM_RX_HOLD_THREAD leader_cpu=%d cpu=%d tid=%u desired=%s after=%s\n",
                    cpuId(), cpu->cpuId(), tid,
                    statusName(desired), statusName(tc->status()));
        }
    }

    migrationRxStateLoadedGlobal = true;
    migrationRxActivatedGlobal = false;

    DPRINTF(LiveMig,
            "LM_RX_HOLD_DONE leader_cpu=%d cpus=%llu memory_ready=%d\n",
            cpuId(), (unsigned long long)cpus.size(),
            migrationRxMemoryReadyGlobal ? 1 : 0);

    this->maybeActivateLoadedRxCpus();
    if (!migrationRxActivatedGlobal && !migrationPollEvent.scheduled()) {
        DPRINTF(LiveMig,
                "LM_RX_ACTIVATE_RETRY leader_cpu=%d tick=%llu\n",
                cpuId(), static_cast<unsigned long long>(curTick()));
        schedule(migrationPollEvent, curTick() + 1);
    }
    return true;
}

void
AtomicSimpleCPU::logMigrationStateSummary(const char *phase) const
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        const ThreadContext *tc = threadContexts[tid];
        const auto &pc = tc->pcState();

        DPRINTF(LiveMig,
                "LM_STATE phase=%s cpu=%d tid=%u status=%s ctx=%d thread=%d "
                "pc=%#llx upc=%llu scfail=%u locked=%d stay=%d\n",
                phase, cpuId(), tid, statusName(tc->status()),
                tc->contextId(), tc->threadId(),
                static_cast<unsigned long long>(pc.instAddr()),
                static_cast<unsigned long long>(pc.microPC()),
                tc->readStCondFailures(), locked ? 1 : 0,
                threadInfo[tid]->stayAtPC ? 1 : 0);

        const auto *isa = tc->getIsaPtr();
        for (const auto *reg_class : isa->regClasses()) {
            if (reg_class->type() == MiscRegClass) {
                continue;
            }

            uint64_t hash = FnvOffsetBasis;
            std::vector<uint8_t> reg_bytes(reg_class->regBytes());
            for (const auto &id : *reg_class) {
                tc->getReg(id, reg_bytes.data());
                hash = fnv1aUpdate(hash, reg_bytes.data(), reg_bytes.size());
            }

            const size_t iter_regs = regClassIterCount(reg_class);
            const size_t total_bytes = iter_regs * reg_class->regBytes();

            DPRINTF(LiveMig,
                    "LM_STATE_REG phase=%s cpu=%d tid=%u class=%s regs=%llu "
                    "bytes=%llu hash=0x%016llx\n",
                    phase, cpuId(), tid, reg_class->name(),
                    (unsigned long long)iter_regs,
                    (unsigned long long)total_bytes,
                    static_cast<unsigned long long>(hash));
        }

        uint64_t misc_hash = FnvOffsetBasis;
        const size_t misc_count = isa->regClasses().at(MiscRegClass)->numRegs();
        for (size_t i = 0; i < misc_count; ++i) {
            const RegVal value = tc->readMiscRegNoEffect(i);
            misc_hash = fnv1aUpdate(
                misc_hash,
                reinterpret_cast<const uint8_t *>(&value),
                sizeof(value));
        }

        DPRINTF(LiveMig,
                "LM_STATE_MISC phase=%s cpu=%d tid=%u regs=%llu bytes=%llu "
                "hash=0x%016llx\n",
                phase, cpuId(), tid,
                (unsigned long long)misc_count,
                (unsigned long long)sizeof(RegVal),
                static_cast<unsigned long long>(misc_hash));
    }
}

DrainState
AtomicSimpleCPU::drain()
{
    // Deschedule any power gating event (if any)
    deschedulePowerGatingEvent();

    if (switchedOut())
        return DrainState::Drained;

    if (!isCpuDrained()) {
        DPRINTF(Drain, "Requesting drain.\n");
        return DrainState::Draining;
    } else {
        if (tickEvent.scheduled())
            deschedule(tickEvent);

        activeThreads.clear();
        DPRINTF(Drain, "Not executing microcode, no need to drain.\n");
        return DrainState::Drained;
    }
}

void
AtomicSimpleCPU::threadSnoop(PacketPtr pkt, ThreadID sender)
{
    DPRINTF(SimpleCPU, "%s received snoop pkt for addr:%#x %s\n",
            __func__, pkt->getAddr(), pkt->cmdString());

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (tid != sender) {
            if (getCpuAddrMonitor(tid)->doMonitor(pkt)) {
                wakeup(tid);
            }

            threadInfo[tid]->thread->getIsaPtr()->handleLockedSnoop(pkt,
                    dcachePort.cacheBlockMask);
        }
    }
}

void
AtomicSimpleCPU::drainResume()
{
    assert(!tickEvent.scheduled());
    if (switchedOut())
        return;

    DPRINTF(SimpleCPU, "Resume\n");
    verifyMemoryMode();

    assert(!threadContexts.empty());

    _status = BaseSimpleCPU::Idle;

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (threadInfo[tid]->thread->status() == ThreadContext::Active) {
            threadInfo[tid]->execContextStats.notIdleFraction = 1;
            activeThreads.push_back(tid);
            _status = BaseSimpleCPU::Running;

            // Tick if any threads active
            if (!tickEvent.scheduled()) {
                schedule(tickEvent, nextCycle());
            }
        } else {
            threadInfo[tid]->execContextStats.notIdleFraction = 0;
        }
    }

    // Reschedule any power gating event (if any)
    schedulePowerGatingEvent();
    scheduleMigrationPoll();
}

bool
AtomicSimpleCPU::tryCompleteDrain()
{
    if (drainState() != DrainState::Draining)
        return false;

    DPRINTF(Drain, "tryCompleteDrain.\n");
    if (!isCpuDrained())
        return false;

    DPRINTF(Drain, "CPU done draining, processing drain event\n");
    signalDrainDone();

    return true;
}

void
AtomicSimpleCPU::switchOut()
{
    BaseSimpleCPU::switchOut();

    if (migrationPollEvent.scheduled()) {
        deschedule(migrationPollEvent);
    }

    assert(!tickEvent.scheduled());
    assert(_status == BaseSimpleCPU::Running || _status == Idle);
    assert(isCpuDrained());
}

void
AtomicSimpleCPU::takeOverFrom(BaseCPU *old_cpu)
{
    BaseSimpleCPU::takeOverFrom(old_cpu);

    // The tick event should have been descheduled by drain()
    assert(!tickEvent.scheduled());
}

void
AtomicSimpleCPU::verifyMemoryMode() const
{
    fatal_if(!system->isAtomicMode(),
            "The atomic CPU requires the memory system to be in "
              "'atomic' mode.");
}

void
AtomicSimpleCPU::activateContext(ThreadID thread_num)
{
    DPRINTF(SimpleCPU, "ActivateContext %d\n", thread_num);

    assert(thread_num < numThreads);

    threadInfo[thread_num]->execContextStats.notIdleFraction = 1;
    Cycles delta = ticksToCycles(threadInfo[thread_num]->thread->lastActivate -
                                 threadInfo[thread_num]->thread->lastSuspend);
    baseStats.numCycles += delta;

    if (!tickEvent.scheduled()) {
        //Make sure ticks are still on multiples of cycles
        schedule(tickEvent, clockEdge(Cycles(0)));
    }
    _status = BaseSimpleCPU::Running;
    if (std::find(activeThreads.begin(), activeThreads.end(), thread_num) ==
        activeThreads.end()) {
        activeThreads.push_back(thread_num);
    }

    BaseCPU::activateContext(thread_num);
}

void
AtomicSimpleCPU::suspendContext(ThreadID thread_num)
{
    DPRINTF(SimpleCPU, "SuspendContext %d\n", thread_num);

    assert(thread_num < numThreads);
    activeThreads.remove(thread_num);

    if (_status == Idle)
        return;

    assert(_status == BaseSimpleCPU::Running);

    threadInfo[thread_num]->execContextStats.notIdleFraction = 0;

    if (activeThreads.empty()) {
        _status = Idle;

        if (tickEvent.scheduled()) {
            deschedule(tickEvent);
        }
    }

    BaseCPU::suspendContext(thread_num);
}

Tick
AtomicSimpleCPU::sendPacket(RequestPort &port, const PacketPtr &pkt)
{
    return port.sendAtomic(pkt);
}

Tick
AtomicSimpleCPU::AtomicCPUDPort::recvAtomicSnoop(PacketPtr pkt)
{
    DPRINTF(SimpleCPU, "%s received atomic snoop pkt for addr:%#x %s\n",
            __func__, pkt->getAddr(), pkt->cmdString());

    // X86 ISA: Snooping an invalidation for monitor/mwait
    for (ThreadID tid = 0; tid < cpu->numThreads; tid++) {
        if (cpu->getCpuAddrMonitor(tid)->doMonitor(pkt)) {
            cpu->wakeup(tid);
        }
    }

    // if snoop invalidates, release any associated locks
    // When run without caches, Invalidation packets will not be received
    // hence we must check if the incoming packets are writes and wakeup
    // the processor accordingly
    if (pkt->isInvalidate() || pkt->isWrite()) {
        DPRINTF(SimpleCPU, "received invalidation for addr:%#x\n",
                pkt->getAddr());
        for (auto &t_info : cpu->threadInfo) {
            t_info->thread->getIsaPtr()->handleLockedSnoop(pkt,
                    cacheBlockMask);
        }
    }

    return 0;
}

void
AtomicSimpleCPU::AtomicCPUDPort::recvFunctionalSnoop(PacketPtr pkt)
{
    DPRINTF(SimpleCPU, "%s received functional snoop pkt for addr:%#x %s\n",
            __func__, pkt->getAddr(), pkt->cmdString());

    // X86 ISA: Snooping an invalidation for monitor/mwait
    for (ThreadID tid = 0; tid < cpu->numThreads; tid++) {
        if (cpu->getCpuAddrMonitor(tid)->doMonitor(pkt)) {
            cpu->wakeup(tid);
        }
    }

    // if snoop invalidates, release any associated locks
    if (pkt->isInvalidate()) {
        DPRINTF(SimpleCPU, "received invalidation for addr:%#x\n",
                pkt->getAddr());
        for (auto &t_info : cpu->threadInfo) {
            t_info->thread->getIsaPtr()->handleLockedSnoop(pkt,
                    cacheBlockMask);
        }
    }
}

bool
AtomicSimpleCPU::genMemFragmentRequest(const RequestPtr &req, Addr frag_addr,
                                       int size, Request::Flags flags,
                                       const std::vector<bool> &byte_enable,
                                       int &frag_size, int &size_left) const
{
    bool predicate = true;
    Addr inst_addr = threadInfo[curThread]->thread->pcState().instAddr();

    frag_size = std::min(
        cacheLineSize() - addrBlockOffset(frag_addr, cacheLineSize()),
        (Addr)size_left);
    size_left -= frag_size;

    // Set up byte-enable mask for the current fragment
    auto it_start = byte_enable.begin() + (size - (frag_size + size_left));
    auto it_end = byte_enable.begin() + (size - size_left);
    if (isAnyActiveElement(it_start, it_end)) {
        req->setVirt(frag_addr, frag_size, flags, dataRequestorId(),
                     inst_addr);
        req->setByteEnable(std::vector<bool>(it_start, it_end));
    } else {
        predicate = false;
    }

    return predicate;
}

Fault
AtomicSimpleCPU::readMem(Addr addr, uint8_t *data, unsigned size,
                         Request::Flags flags,
                         const std::vector<bool> &byte_enable)
{
    SimpleExecContext &t_info = *threadInfo[curThread];
    SimpleThread *thread = t_info.thread;

    // use the CPU's statically allocated read request and packet objects
    const RequestPtr &req = data_read_req;

    if (traceData)
        traceData->setMem(addr, size, flags);

    dcache_latency = 0;

    req->taskId(taskId());

    Addr frag_addr = addr;
    int frag_size = 0;
    int size_left = size;
    bool predicate;
    Fault fault = NoFault;

    while (1) {
        predicate = genMemFragmentRequest(req, frag_addr, size, flags,
                                          byte_enable, frag_size, size_left);

        // translate to physical address
        if (predicate) {
            fault = thread->mmu->translateAtomic(req, thread->getTC(),
                                                 BaseMMU::Read);
        }

        // Now do the access.
        if (predicate && fault == NoFault &&
            !req->getFlags().isSet(Request::NO_ACCESS)) {
            Packet pkt(req, Packet::makeReadCmd(req));
            pkt.dataStatic(data);

            if (req->isLocalAccess()) {
                dcache_latency += req->localAccessor(thread->getTC(), &pkt);
            } else {
                dcache_latency += sendPacket(dcachePort, &pkt);
            }
            dcache_access = true;

            panic_if(pkt.isError(), "Data fetch (%s) failed: %s",
                    pkt.getAddrRange().to_string(), pkt.print());

            if (req->isLLSC()) {
                thread->getIsaPtr()->handleLockedRead(req);
            }
        }

        //If there's a fault, return it
        if (fault != NoFault)
            return req->isPrefetch() ? NoFault : fault;

        // If we don't need to access further cache lines, stop now.
        if (size_left == 0) {
            if (req->isLockedRMW() && fault == NoFault) {
                assert(!locked);
                locked = true;
            }
            return fault;
        }

        /*
         * Set up for accessing the next cache line.
         */
        frag_addr += frag_size;

        //Move the pointer we're reading into to the correct location.
        data += frag_size;
    }
}

Fault
AtomicSimpleCPU::writeMem(uint8_t *data, unsigned size, Addr addr,
                          Request::Flags flags, uint64_t *res,
                          const std::vector<bool>& byte_enable)
{
    SimpleExecContext &t_info = *threadInfo[curThread];
    SimpleThread *thread = t_info.thread;
    static uint8_t zero_array[64] = {};

    if (data == NULL) {
        assert(size <= 64);
        assert(flags & Request::STORE_NO_DATA);
        // This must be a cache block cleaning request
        data = zero_array;
    }

    // use the CPU's statically allocated write request and packet objects
    const RequestPtr &req = data_write_req;

    if (traceData)
        traceData->setMem(addr, size, flags);

    dcache_latency = 0;

    req->taskId(taskId());

    Addr frag_addr = addr;
    int frag_size = 0;
    int size_left = size;
    [[maybe_unused]] int curr_frag_id = 0;
    bool predicate;
    Fault fault = NoFault;

    while (1) {
        predicate = genMemFragmentRequest(req, frag_addr, size, flags,
                                          byte_enable, frag_size, size_left);

        // translate to physical address
        if (predicate)
            fault = thread->mmu->translateAtomic(req, thread->getTC(),
                                                 BaseMMU::Write);

        // Now do the access.
        if (predicate && fault == NoFault) {
            bool do_access = true;  // flag to suppress cache access

            if (req->isLLSC()) {
                assert(curr_frag_id == 0);
                do_access = thread->getIsaPtr()->handleLockedWrite(req,
                        dcachePort.cacheBlockMask);
            } else if (req->isSwap()) {
                assert(curr_frag_id == 0);
                if (req->isCondSwap()) {
                    assert(res);
                    req->setExtraData(*res);
                }
            }

            if (do_access && !req->getFlags().isSet(Request::NO_ACCESS)) {
                Packet pkt(req, Packet::makeWriteCmd(req));
                pkt.dataStatic(data);

                if (req->isLocalAccess()) {
                    dcache_latency +=
                        req->localAccessor(thread->getTC(), &pkt);
                } else {
                    dcache_latency += sendPacket(dcachePort, &pkt);

                    // Notify other threads on this CPU of write
                    threadSnoop(&pkt, curThread);
                }
                dcache_access = true;
                panic_if(pkt.isError(), "Data write (%s) failed: %s",
                        pkt.getAddrRange().to_string(), pkt.print());
                if (req->isSwap()) {
                    assert(res && curr_frag_id == 0);
                    memcpy(res, pkt.getConstPtr<uint8_t>(), size);
                }
            }

            if (res && !req->isSwap()) {
                *res = req->getExtraData();
            }
        }


        //If there's a fault or we don't need to access a second cache line,
        //stop now.
        if (fault != NoFault || size_left == 0) {
            if (req->isLockedRMW() && fault == NoFault) {
                assert(!req->isMasked());
                locked = false;
            }

            //Supress faults from prefetches.
            return req->isPrefetch() ? NoFault : fault;
        }

        /*
         * Set up for accessing the next cache line.
         */
        frag_addr += frag_size;

        //Move the pointer we're reading into to the correct location.
        data += frag_size;

        curr_frag_id++;
    }
}

Fault
AtomicSimpleCPU::amoMem(Addr addr, uint8_t* data, unsigned size,
                        Request::Flags flags, AtomicOpFunctorPtr amo_op)
{
    SimpleExecContext &t_info = *threadInfo[curThread];
    SimpleThread *thread = t_info.thread;

    // use the CPU's statically allocated amo request and packet objects
    const RequestPtr &req = data_amo_req;

    if (traceData)
        traceData->setMem(addr, size, flags);

    //The address of the second part of this access if it needs to be split
    //across a cache line boundary.
    Addr secondAddr = roundDown(addr + size - 1, cacheLineSize());

    // AMO requests that access across a cache line boundary are not
    // allowed since the cache does not guarantee AMO ops to be executed
    // atomically in two cache lines
    // For ISAs such as x86 that requires AMO operations to work on
    // accesses that cross cache-line boundaries, the cache needs to be
    // modified to support locking both cache lines to guarantee the
    // atomicity.
    panic_if(secondAddr > addr,
        "AMO request should not access across a cache line boundary.");

    dcache_latency = 0;

    req->taskId(taskId());
    req->setVirt(addr, size, flags, dataRequestorId(),
                 thread->pcState().instAddr(), std::move(amo_op));

    // translate to physical address
    Fault fault = thread->mmu->translateAtomic(
        req, thread->getTC(), BaseMMU::Write);

    // Now do the access.
    if (fault == NoFault && !req->getFlags().isSet(Request::NO_ACCESS)) {
        // We treat AMO accesses as Write accesses with SwapReq command
        // data will hold the return data of the AMO access
        Packet pkt(req, Packet::makeWriteCmd(req));
        pkt.dataStatic(data);

        if (req->isLocalAccess()) {
            dcache_latency += req->localAccessor(thread->getTC(), &pkt);
        } else {
            dcache_latency += sendPacket(dcachePort, &pkt);
        }

        dcache_access = true;

        panic_if(pkt.isError(), "Atomic access (%s) failed: %s",
                pkt.getAddrRange().to_string(), pkt.print());
        assert(!req->isLLSC());
    }

    if (fault != NoFault && req->isPrefetch()) {
        return NoFault;
    }

    //If there's a fault and we're not doing prefetch, return it
    return fault;
}

void
AtomicSimpleCPU::tick()
{
    DPRINTF(SimpleCPU, "Tick\n");
    if (migrationRxRole()) {
        auto budget_it = migrationTickTraceBudget.find(cpuId());
        if (budget_it != migrationTickTraceBudget.end() && budget_it->second > 0) {
            DPRINTF(LiveMig,
                    "LM_TICK cpu=%d tid=%u status=%d active_threads=%llu pc=%#llx tick=%llu\n",
                    cpuId(), curThread, (int)_status,
                    (unsigned long long)activeThreads.size(),
                    (unsigned long long)threadInfo[curThread]->thread->pcState().instAddr(),
                    (unsigned long long)curTick());
            --budget_it->second;
        }
    }

    // Change thread if multi-threaded
    swapActiveThread();

    // Set memory request ids to current thread
    if (numThreads > 1) {
        ContextID cid = threadContexts[curThread]->contextId();

        ifetch_req->setContext(cid);
        data_read_req->setContext(cid);
        data_write_req->setContext(cid);
        data_amo_req->setContext(cid);
    }

    SimpleExecContext &t_info = *threadInfo[curThread];
    SimpleThread *thread = t_info.thread;

    Tick latency = 0;

    for (int i = 0; i < width || locked; ++i) {
        baseStats.numCycles++;
        updateCycleCounters(BaseCPU::CPU_STATE_ON);

        if (!curStaticInst || !curStaticInst->isDelayedCommit()) {
            checkForInterrupts();
            checkPcEventQueue();
        }

        // We must have just got suspended by a PC event
        if (_status == Idle) {
            tryCompleteDrain();
            return;
        }

        serviceInstCountEvents();

        Fault fault = NoFault;

        const PCStateBase &pc = thread->pcState();

        bool needToFetch = !isRomMicroPC(pc.microPC()) && !curMacroStaticInst;
        if (needToFetch) {
            ifetch_req->taskId(taskId());
            setupFetchRequest(ifetch_req);
            fault = thread->mmu->translateAtomic(ifetch_req, thread->getTC(),
                                                 BaseMMU::Execute);
        }

        if (fault == NoFault) {
            Tick icache_latency = 0;
            bool icache_access = false;
            dcache_access = false; // assume no dcache access

            if (needToFetch) {
                // This is commented out because the decoder would act like
                // a tiny cache otherwise. It wouldn't be flushed when needed
                // like the I cache. It should be flushed, and when that works
                // this code should be uncommented.
                //Fetch more instruction memory if necessary
                //if (decoder.needMoreBytes())
                //{
                    icache_access = true;
                    icache_latency = fetchInstMem();
                //}
            }

            preExecute();

            Tick stall_ticks = 0;
            if (curStaticInst) {
                fault = curStaticInst->execute(&t_info, traceData);

                // keep an instruction count
                if (fault == NoFault) {
                    postExecute();
                    countInst();
                    ppCommit->notify(std::make_pair(thread, curStaticInst));
                } else if (traceData) {
                    traceFault();
                }

                if (fault != NoFault &&
                    std::dynamic_pointer_cast<SyscallRetryFault>(fault)) {
                    // Retry execution of system calls after a delay.
                    // Prevents immediate re-execution since conditions which
                    // caused the retry are unlikely to change every tick.
                    stall_ticks += clockEdge(syscallRetryLatency) - curTick();
                }
            }

            // @todo remove me after debugging with legion done
            if (curStaticInst && (!curStaticInst->isMicroop() ||
                        curStaticInst->isFirstMicroop())) {
                instCnt++;
            }

            if (simulate_inst_stalls && icache_access)
                stall_ticks += icache_latency;

            if (simulate_data_stalls && dcache_access)
                stall_ticks += dcache_latency;

            if (stall_ticks) {
                // the atomic cpu does its accounting in ticks, so
                // keep counting in ticks but round to the clock
                // period
                latency += divCeil(stall_ticks, clockPeriod()) *
                    clockPeriod();
            }

        }
        if (fault != NoFault || !t_info.stayAtPC)
            advancePC(fault);
    }

    if (tryCompleteDrain())
        return;

    // instruction takes at least one cycle
    if (latency < clockPeriod())
        latency = clockPeriod();

    if (_status != Idle)
        reschedule(tickEvent, curTick() + latency, true);
}

Tick
AtomicSimpleCPU::fetchInstMem()
{
    auto &decoder = threadInfo[curThread]->thread->decoder;

    Packet pkt = Packet(ifetch_req, MemCmd::ReadReq);

    // ifetch_req is initialized to read the instruction
    // directly into the CPU object's inst field.
    pkt.dataStatic(decoder->moreBytesPtr());

    Tick latency = sendPacket(icachePort, &pkt);
    panic_if(pkt.isError(), "Instruction fetch (%s) failed: %s",
            pkt.getAddrRange().to_string(), pkt.print());

    return latency;
}

void
AtomicSimpleCPU::regProbePoints()
{
    BaseCPU::regProbePoints();

    ppCommit = new ProbePointArg<std::pair<SimpleThread*, const StaticInstPtr>>
                                (getProbeManager(), "Commit");
}

void
AtomicSimpleCPU::printAddr(Addr a)
{
    dcachePort.printAddr(a);
}

} // namespace gem5
