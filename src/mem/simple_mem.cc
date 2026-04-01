/*
 * Copyright (c) 2010-2013, 2015 ARM Limited
 * All rights reserved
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
 * Copyright (c) 2001-2005 The Regents of The University of Michigan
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

#include "mem/simple_mem.hh"

#include "base/cprintf.hh"
#include "base/random.hh"
#include "base/trace.hh"
#include "debug/Drain.hh"
#include "cpu/simple/atomic.hh"

/*
    Fixed by m0ng
*/
#include <iomanip>   // std::setw, std::setfill
#include <sstream>   // std::ostringstream
#include <fcntl.h>   // O_WRONLY, O_CREAT, O_TRUNC
#include <unistd.h>  // open, close, ::write
#include <cstdio>
#include <cstring>
#include <string>
#include <algorithm>
#include <cerrno>
#include <fstream>

#include "debug/m0ngMemCtrl.hh"
#include "debug/m0ngMig.hh"
/*
    Until Here
*/


/*
    Fixed by m0ng
*/
static inline uint8_t _hexNibble(char c) {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    c |= 0x20; // 대문자 → 소문자
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + (c - 'a'));
    return 0; // 방어적 처리
}

static std::vector<uint8_t> hexToBytes(const std::string& hex, unsigned size)
{
    // size 길이만큼(부족하면 0으로 패딩) 출력
    std::vector<uint8_t> out(size, 0);

    const size_t hex_len = hex.size();
    const size_t n = std::min<size_t>(size, hex_len / 2);

    for (size_t i = 0; i < n; ++i) {
        const uint8_t hi = _hexNibble(hex[2 * i]);
        const uint8_t lo = _hexNibble(hex[2 * i + 1]);
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out;
}


static bool
hexToBytesExact(const std::string &hex, std::vector<uint8_t> &out)
{
    if ((hex.size() % 2) != 0)
        return false;

    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const uint8_t hi = _hexNibble(hex[i]);
        const uint8_t lo = _hexNibble(hex[i + 1]);
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

static constexpr gem5::Addr IntegrityPageBytes = 4096;
static constexpr gem5::Addr IntegrityPageMask = ~(static_cast<gem5::Addr>(IntegrityPageBytes) - 1);

static uint64_t
fnv1a64(const uint8_t *data, size_t size)
{
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool
parseUnsigned(const std::string &text, uint64_t &value)
{
    char *end = nullptr;
    errno = 0;
    value = std::strtoull(text.c_str(), &end, 0);
    return errno == 0 && end != nullptr && *end == '\0';
}

static std::string
bytesToHexExact(const uint8_t *data, size_t size)
{
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    for (size_t i = 0; i < size; ++i) {
        os << std::setw(2) << static_cast<unsigned>(data[i]);
    }
    return os.str();
}


static std::string
pageManifestPath(const std::string &log_path)
{
    return log_path + ".pages";
}

static std::string
tmpPageManifestPath(const std::string &log_path)
{
    return log_path + ".pages.tmp";
}
/*
    Until Here
*/

static void ensureWatchFileExists(const std::string& path)
{
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        perror("SimpleMemory::ensureWatchFileExists: open");
        fatal("Failed to create/watch file %s\n", path.c_str());
    }
    ::close(fd);
}

static void writeAllOrFatal(int fd, const char* buf, size_t len,
                            const char* what)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror(what);
            fatal("Failed to write migration record (%s)\n", what);
        }
        off += static_cast<size_t>(n);
    }
}

static void drainInotifyFd(int fd)
{
    for (;;) {
        char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0)
            break;
    }
}


namespace gem5
{

namespace memory
{

SimpleMemory::SimpleMemory(const SimpleMemoryParams &p) :
    AbstractMemory(p),
    port(name() + ".port", *this), latency(p.latency),
    latency_var(p.latency_var), bandwidth(p.bandwidth), isBusy(false),
    retryReq(false), retryResp(false),
    releaseEvent([this]{ release(); }, name()),
    dequeueEvent([this]{ dequeue(); }, name()),
    txCutoverCheckEvent([this]{ pollTxCutoverReady(); },
                        name() + ".tx_cutover_check"),
    rxLogPollEvent([this]{ pollRxLogProgress(); },
                   name() + ".rx_log_poll"),
    /*
        Fixed by m0ng
    */
    enableLogTx(p.enable_log_tx),
    enableLogRx(p.enable_log_rx),
    logPath(p.log_path.empty() ? "/dev/shm/m0ng.log": p.log_path),
    triPath(p.tri_path.empty() ? "/dev/shm/m0ng.tri": p.tri_path)
    /*
        Until Here
    */
{
}

void
SimpleMemory::init()
{
    AbstractMemory::init();

    // allow unconnected memories as this is used in several ruby
    // systems at the moment
    if (port.isConnected()) {
        port.sendRangeChange();
    }

    /*
        Fixed by m0ng
    */
    if (enableLogTx) {
        openLogFd();
        if (!txCutoverCheckEvent.scheduled()) {
            schedule(txCutoverCheckEvent, curTick() + 1);
        }
    }

    if (enableLogRx) {
        blocked = true;
        startLogWatch();
        if (!rxLogPollEvent.scheduled()) {
            schedule(rxLogPollEvent, curTick() + 1);
        }
    }

    initMigPoll();
    /*
        Until Here
    */
}

Tick
SimpleMemory::recvAtomic(PacketPtr pkt)
{
    panic_if(pkt->cacheResponding(), "Should not see packets where cache "
             "is responding");

    /*
        Fixed by m0ng + GPT
        Atomic CPU also enters through recvAtomic(), so the migration TX logic
        must live here, not only in recvTimingReq().

        Also, for exact replay we must log the *committed post-image* left in
        memory after the access, not the request payload itself. This avoids
        corrupt replay for failed StoreCond, SwapReq/CAS, and other RMW-style
        writes.
    */
    if (enableLogRx && blocked) {
        panic("Atomic recvAtomic() hit while RX memory is blocked. In atomic mode\n"
              "the memory object cannot asynchronously stall a requester. Keep\n"
              "Machine B CPUs quiesced until the trigger unblocks memory.\n");
    }

    bool capture_post = false;
    Addr write_addr = 0;
    unsigned write_size = 0;
    std::vector<uint8_t> before;

    if (enableLogTx && txCutoverStarted && pkt->isWrite()) {
        panic("Post-cutover write observed on TX memory path: addr=%#llx size=%u cmd=%s.\n"
              "This means Machine A is still mutating guest memory after the\n"
              "cutover barrier was emitted. Freeze CPUs/devices before\n"
              "starting Machine B.\n",
              pkt->getAddr(), pkt->getSize(), pkt->cmdString());
    }

    if (enableLogTx && pmemAddr && pkt->isWrite() && pkt->getSize() != 0) {
        const Addr addr = pkt->getAddr();
        const Addr end = addr + pkt->getSize() - 1;

        if (getAddrRange().contains(addr) && getAddrRange().contains(end)) {
            capture_post = true;
            write_addr = addr;
            write_size = pkt->getSize();

            const uint8_t* host = toHostAddr(write_addr);
            before.assign(host, host + write_size);
        }
    }

    access(pkt);

    if (capture_post) {
        const uint8_t* after = toHostAddr(write_addr);

        if (!std::equal(before.begin(), before.end(), after)) {
            writeLog(write_addr, after, write_size);

            std::ostringstream oss;
            for (unsigned i = 0; i < write_size; ++i) {
                oss << std::hex << std::setw(2) << std::setfill('0')
                    << static_cast<unsigned>(after[i]);
            }

            DPRINTF(m0ngMemCtrl,
                    "[SENDER][COMMITTED] addr=0x%llx size=%u data=%s\n",
                    static_cast<unsigned long long>(write_addr),
                    write_size, oss.str().c_str());
        } else {
            DPRINTF(m0ngMemCtrl,
                    "[SENDER][COMMITTED] addr=0x%llx size=%u unchanged\n",
                    static_cast<unsigned long long>(write_addr),
                    write_size);
        }
    }

    return getLatency();
}

Tick
SimpleMemory::recvAtomicBackdoor(PacketPtr pkt, MemBackdoorPtr &_backdoor)
{
    Tick latency = recvAtomic(pkt);
    getBackdoor(_backdoor);
    return latency;
}

void
SimpleMemory::recvFunctional(PacketPtr pkt)
{
    bool capture_post = false;
    Addr write_addr = 0;
    unsigned write_size = 0;
    std::vector<uint8_t> before;

    if (enableLogTx && txCutoverStarted && pkt->isWrite()) {
        panic("Post-cutover functional write observed on TX memory path: addr=%#llx size=%u cmd=%s.\n"
              "This usually means cache/device state was still being written back after the\n"
              "cutover barrier. Flush dirty state before publishing the receiver.\n",
              pkt->getAddr(), pkt->getSize(), pkt->cmdString());
    }

    if (enableLogTx && pmemAddr && pkt->isWrite() && pkt->getSize() != 0) {
        const Addr addr = pkt->getAddr();
        const Addr end = addr + pkt->getSize() - 1;
        if (getAddrRange().contains(addr) && getAddrRange().contains(end)) {
            capture_post = true;
            write_addr = addr;
            write_size = pkt->getSize();
            const uint8_t *host = toHostAddr(write_addr);
            before.assign(host, host + write_size);
        }
    }

    pkt->pushLabel(name());

    functionalAccess(pkt);

    bool done = false;
    auto p = packetQueue.begin();
    // potentially update the packets in our packet queue as well
    while (!done && p != packetQueue.end()) {
        done = pkt->trySatisfyFunctional(p->pkt);
        ++p;
    }

    pkt->popLabel();

    if (capture_post) {
        const uint8_t *after = toHostAddr(write_addr);

        if (!std::equal(before.begin(), before.end(), after)) {
            writeLog(write_addr, after, write_size);

            std::ostringstream oss;
            for (unsigned i = 0; i < write_size; ++i) {
                oss << std::hex << std::setw(2) << std::setfill('0')
                    << static_cast<unsigned>(after[i]);
            }

            DPRINTF(m0ngMemCtrl,
                    "[SENDER][FUNC_COMMITTED] addr=0x%llx size=%u data=%s\n",
                    static_cast<unsigned long long>(write_addr),
                    write_size, oss.str().c_str());
        } else {
            DPRINTF(m0ngMemCtrl,
                    "[SENDER][FUNC_COMMITTED] addr=0x%llx size=%u unchanged\n",
                    static_cast<unsigned long long>(write_addr),
                    write_size);
        }
    }
}

void
SimpleMemory::recvMemBackdoorReq(const MemBackdoorReq &req,
        MemBackdoorPtr &_backdoor)
{
    getBackdoor(_backdoor);
}

bool
SimpleMemory::recvTimingReq(PacketPtr pkt)
{
    /*
        Fixed by m0ng + GPT
        RX blocked 상태에서 timing 요청에 가짜 0 응답을 보내면, Machine B가
        cutover 전에 이미 잘못된 값으로 부팅/실행을 진행한다. 스크린샷의
        early boot kernel oops는 이 경로와 정합적이다.

        Timing 경로에서는 요청을 "받지 않고(false)" 상위가 들고 있게 만든 뒤,
        trigger 시점에 sendRetryReq()로 다시 보내게 해야 한다.
    */
    if (enableLogRx && blocked)
    {
        retryReq = true;

        DPRINTF(m0ngMig,
                "[SimpleMemory Receiver] BLOCK timing req cmd=%s addr=%#llx size=%u while migration stream active\n",
                pkt->cmdString(),
                (unsigned long long)pkt->getAddr(),
                pkt->getSize());

        return false;
    }
    /*
        Until Here
    */


    panic_if(pkt->cacheResponding(), "Should not see packets where cache "
             "is responding");

    panic_if(!(pkt->isRead() || pkt->isWrite()),
             "Should only see read and writes at memory controller, "
             "saw %s to %#llx\n", pkt->cmdString(), pkt->getAddr());


    // we should not get a new request after committing to retry the
    // current one, but unfortunately the CPU violates this rule, so
    // simply ignore it for now
    if (retryReq)
        return false;

    // if we are busy with a read or write, remember that we have to
    // retry
    if (isBusy) {
        retryReq = true;
        return false;
    }

    // technically the packet only reaches us after the header delay,
    // and since this is a memory controller we also need to
    // deserialise the payload before performing any write operation
    Tick receive_delay = pkt->headerDelay + pkt->payloadDelay;
    pkt->headerDelay = pkt->payloadDelay = 0;

    // update the release time according to the bandwidth limit, and
    // do so with respect to the time it takes to finish this request
    // rather than long term as it is the short term data rate that is
    // limited for any real memory

    // calculate an appropriate tick to release to not exceed
    // the bandwidth limit
    Tick duration = pkt->getSize() * bandwidth;

    // only consider ourselves busy if there is any need to wait
    // to avoid extra events being scheduled for (infinitely) fast
    // memories
    if (duration != 0) {
        schedule(releaseEvent, curTick() + duration);
        isBusy = true;
    }

    // go ahead and deal with the packet and put the response in the
    // queue if there is one
    bool needsResponse = pkt->needsResponse();
    recvAtomic(pkt);
    // turn packet around to go back to requestor if response expected
    if (needsResponse) {
        // recvAtomic() should already have turned packet into
        // atomic response
        assert(pkt->isResponse());

        Tick when_to_send = curTick() + receive_delay + getLatency();

        // typically this should be added at the end, so start the
        // insertion sort with the last element, also make sure not to
        // re-order in front of some existing packet with the same
        // address, the latter is important as this memory effectively
        // hands out exclusive copies (shared is not asserted)
        auto i = packetQueue.end();
        if (!packetQueue.empty()) {
            --i;
            while (i != packetQueue.begin() && when_to_send < i->tick &&
                   !i->pkt->matchAddr(pkt))
                --i;
            ++i;
        }

        packetQueue.emplace(i, pkt, when_to_send);

        if (!retryResp && !dequeueEvent.scheduled())
            schedule(dequeueEvent, packetQueue.back().tick);
    } else {
        pendingDelete.reset(pkt);
    }

    return true;
}

void
SimpleMemory::release()
{
    assert(isBusy);
    isBusy = false;
    if (retryReq) {
        retryReq = false;
        port.sendRetryReq();
    }
}

void
SimpleMemory::dequeue()
{
    assert(!packetQueue.empty());
    DeferredPacket deferred_pkt = packetQueue.front();

    retryResp = !port.sendTimingResp(deferred_pkt.pkt);

    if (!retryResp) {
        packetQueue.pop_front();

        // if the queue is not empty, schedule the next dequeue event,
        // otherwise signal that we are drained if we were asked to do so
        if (!packetQueue.empty()) {
            // if there were packets that got in-between then we
            // already have an event scheduled, so use re-schedule
            reschedule(dequeueEvent,
                       std::max(packetQueue.front().tick, curTick()), true);
        } else if (drainState() == DrainState::Draining) {
            DPRINTF(Drain, "Draining of SimpleMemory complete\n");
            signalDrainDone();
        }
    }
}

Tick
SimpleMemory::getLatency() const
{
    return latency +
        (latency_var ? rng->random<Tick>(0, latency_var) : 0);
}

void
SimpleMemory::recvRespRetry()
{
    assert(retryResp);

    dequeue();
}

Port &
SimpleMemory::getPort(const std::string &if_name, PortID idx)
{
    if (if_name != "port") {
        return AbstractMemory::getPort(if_name, idx);
    } else {
        return port;
    }
}

DrainState
SimpleMemory::drain()
{
    if (!packetQueue.empty()) {
        DPRINTF(Drain, "SimpleMemory Queue has requests, waiting to drain\n");
        return DrainState::Draining;
    } else {
        return DrainState::Drained;
    }
}

SimpleMemory::MemoryPort::MemoryPort(const std::string& _name,
                                     SimpleMemory& _memory)
    : ResponsePort(_name), mem(_memory)
{ }

AddrRangeList
SimpleMemory::MemoryPort::getAddrRanges() const
{
    AddrRangeList ranges;
    ranges.push_back(mem.getAddrRange());
    return ranges;
}

Tick
SimpleMemory::MemoryPort::recvAtomic(PacketPtr pkt)
{
    return mem.recvAtomic(pkt);
}

Tick
SimpleMemory::MemoryPort::recvAtomicBackdoor(
        PacketPtr pkt, MemBackdoorPtr &_backdoor)
{
    return mem.recvAtomicBackdoor(pkt, _backdoor);
}

void
SimpleMemory::MemoryPort::recvFunctional(PacketPtr pkt)
{
    mem.recvFunctional(pkt);
}

void
SimpleMemory::MemoryPort::recvMemBackdoorReq(const MemBackdoorReq &req,
        MemBackdoorPtr &backdoor)
{
    mem.recvMemBackdoorReq(req, backdoor);
}

bool
SimpleMemory::MemoryPort::recvTimingReq(PacketPtr pkt)
{
    return mem.recvTimingReq(pkt);
}

void
SimpleMemory::MemoryPort::recvRespRetry()
{
    mem.recvRespRetry();
}

/*
    Fixed by m0ng
*/
// This is for TX
void
SimpleMemory::openLogFd()
{
    if ( logFd != -1 ) return;

    logFd = open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    if ( logFd == -1 )
    {
        perror("SimpleMemory::openLogFd: open");
        fatal("Failed to open log file %s\n", logPath.c_str());
    }
}

void
SimpleMemory::closeLogFd()
{
    if ( logFd != -1 )
    {
        close(logFd);
        logFd = -1;
    }
}

void
SimpleMemory::noteTouchedPages(std::set<Addr> &pages, Addr addr, unsigned data_len)
{
    if (data_len == 0)
        return;

    const Addr first = addr & IntegrityPageMask;
    const Addr last = (addr + data_len - 1) & IntegrityPageMask;
    for (Addr page = first; ; page += IntegrityPageBytes) {
        pages.insert(page);
        if (page == last)
            break;
    }
}

bool
SimpleMemory::writeTouchedPagesManifest(size_t &num_pages, std::string &error)
{
    num_pages = 0;

    const std::string tmp_path = tmpPageManifestPath(logPath);
    const std::string final_path = pageManifestPath(logPath);

    std::ofstream os(tmp_path.c_str(), std::ios::out | std::ios::trunc);
    if (!os.is_open()) {
        error = csprintf("cannot open '%s': %s", tmp_path, std::strerror(errno));
        return false;
    }

    os << "LMPAGES 1\n";
    os << "META pages " << txTouchedPages.size() << " bytes "
       << IntegrityPageBytes << "\n";

    for (Addr page : txTouchedPages) {
        const Addr end = page + IntegrityPageBytes - 1;
        if (!getAddrRange().contains(page) || !getAddrRange().contains(end))
            continue;

        const uint8_t *host = toHostAddr(page);
        const uint64_t hash = fnv1a64(host, IntegrityPageBytes);
        os << "PAGE 0x" << std::hex << page << std::dec
           << " " << IntegrityPageBytes
           << " 0x" << std::hex << hash << std::dec
           << " " << bytesToHexExact(host, IntegrityPageBytes)
           << "\n";

        DPRINTF(m0ngMemCtrl,
                "[SENDER][PAGE_HASH] page=0x%llx hash=0x%llx bytes=%u\n",
                (unsigned long long)page,
                (unsigned long long)hash,
                (unsigned)IntegrityPageBytes);
        ++num_pages;
    }

    os << "END\n";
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

    int fd = ::open(final_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (::fsync(fd) != 0) {
            error = csprintf("fsync(%s) failed: %s",
                             final_path, std::strerror(errno));
            ::close(fd);
            return false;
        }
        ::close(fd);
    }

    return true;
}

bool
SimpleMemory::applyTouchedPagesManifest(size_t &applied_pages,
                                        size_t &verified_pages,
                                        std::string &error)
{
    applied_pages = 0;
    verified_pages = 0;

    const std::string path = pageManifestPath(logPath);
    std::ifstream is(path.c_str());
    if (!is.is_open()) {
        error = csprintf("touched-page manifest missing: %s", path);
        return false;
    }

    std::string magic;
    int version = 0;
    if (!(is >> magic >> version) || magic != "LMPAGES" || version != 1) {
        error = csprintf("bad touched-page manifest header in '%s'", path);
        return false;
    }

    std::string line;
    std::getline(is, line);

    while (std::getline(is, line)) {
        if (line.empty())
            continue;

        std::istringstream ls(line);
        std::string tag;
        ls >> tag;

        if (tag == "META")
            continue;

        if (tag == "END")
            return true;

        if (tag != "PAGE") {
            error = csprintf("unknown manifest tag '%s' in '%s'",
                             tag, path);
            return false;
        }

        std::string paddr_tok, size_tok, hash_tok, hex_tok;
        uint64_t paddr = 0, size = 0, expected_hash = 0;
        ls >> paddr_tok >> size_tok >> hash_tok >> hex_tok;
        if (!parseUnsigned(paddr_tok, paddr) ||
            !parseUnsigned(size_tok, size) ||
            !parseUnsigned(hash_tok, expected_hash)) {
            error = csprintf("bad PAGE line: %s", line);
            return false;
        }

        if (size != IntegrityPageBytes) {
            error = csprintf("unexpected page size %llu for page %#llx",
                             (unsigned long long)size,
                             (unsigned long long)paddr);
            return false;
        }

        std::vector<uint8_t> bytes;
        if (!hexToBytesExact(hex_tok, bytes) || bytes.size() != size) {
            error = csprintf("bad PAGE payload for page %#llx",
                             (unsigned long long)paddr);
            return false;
        }

        const uint64_t file_hash = fnv1a64(bytes.data(), bytes.size());
        if (file_hash != expected_hash) {
            error = csprintf("manifest hash mismatch page=%#llx expected=%#llx got=%#llx",
                             (unsigned long long)paddr,
                             (unsigned long long)expected_hash,
                             (unsigned long long)file_hash);
            return false;
        }

        const Addr addr = static_cast<Addr>(paddr);
        const Addr end = addr + IntegrityPageBytes - 1;
        if (!getAddrRange().contains(addr) || !getAddrRange().contains(end)) {
            error = csprintf("page %#llx out of SimpleMemory range",
                             (unsigned long long)addr);
            return false;
        }

        uint8_t *host = const_cast<uint8_t *>(toHostAddr(addr));
        std::memcpy(host, bytes.data(), bytes.size());
        ++applied_pages;

        const uint64_t verify_hash = fnv1a64(host, bytes.size());
        const bool ok = (verify_hash == expected_hash);
        DPRINTF(m0ngMemCtrl,
                "[RECEIVER][PAGE_VERIFY] page=0x%llx expected=0x%llx actual=0x%llx status=%s\n",
                (unsigned long long)addr,
                (unsigned long long)expected_hash,
                (unsigned long long)verify_hash,
                ok ? "OK" : "FAIL");

        if (!ok) {
            error = csprintf("post-apply page hash mismatch page=%#llx expected=%#llx got=%#llx",
                             (unsigned long long)addr,
                             (unsigned long long)expected_hash,
                             (unsigned long long)verify_hash);
            return false;
        }

        ++verified_pages;
    }

    return true;
}

void
SimpleMemory::writeLog(Addr addr, const uint8_t* data, unsigned data_len)
{
    if (logFd == -1)
        return;

    static const unsigned CHUNK = 64;
    for (unsigned off = 0; off < data_len; off += CHUNK) {
        const unsigned len = std::min(CHUNK, data_len - off);
        const Addr a = addr + off;
        const uint64_t seq = ++txSeq;

        char head[96];
        int head_len = snprintf(head, sizeof(head), "W %llu 0x%llx %u ",
                                (unsigned long long)seq,
                                (unsigned long long)a, len);
        if (head_len <= 0)
            return;

        std::string hex;
        hex.reserve(len * 2);
        static const char* H = "0123456789ABCDEF";
        for (unsigned i = 0; i < len; ++i) {
            uint8_t b = data[off + i];
            hex.push_back(H[(b >> 4) & 0xF]);
            hex.push_back(H[b & 0xF]);
        }

        std::string line = std::string(head, head_len) + hex + "\n";
        writeAllOrFatal(logFd, line.data(), line.size(),
                        "SimpleMemory::writeLog");
        noteTouchedPages(txTouchedPages, a, len);
    }
}

void
SimpleMemory::writeBarrier()
{
    if (logFd == -1)
        return;

    char line[64];
    int len = snprintf(line, sizeof(line), "B %llu\n",
                       (unsigned long long)txSeq);
    if (len <= 0)
        return;

    writeAllOrFatal(logFd, line, static_cast<size_t>(len),
                    "SimpleMemory::writeBarrier");
}

uint64_t
SimpleMemory::computeFullMemoryHash() const
{
    const Addr start = getAddrRange().start();
    const uint64_t bytes = getAddrRange().size();
    const uint8_t *host = toHostAddr(start);
    return fnv1a64(host, bytes);
}

void
SimpleMemory::writeFullHashRecord()
{
    if (logFd == -1)
        return;

    const uint64_t bytes = getAddrRange().size();
    txFullHash = computeFullMemoryHash();

    char line[128];
    int len = snprintf(line, sizeof(line), "H %llu %llu 0x%llx\n",
                       (unsigned long long)txSeq,
                       (unsigned long long)bytes,
                       (unsigned long long)txFullHash);
    if (len <= 0)
        return;

    writeAllOrFatal(logFd, line, static_cast<size_t>(len),
                    "SimpleMemory::writeFullHashRecord");
}

void
SimpleMemory::appendMemoryHashResult(const char *role, uint64_t hash, bool ok)
{
    std::ofstream os(logPath.c_str(), std::ios::out | std::ios::app);
    if (!os.is_open())
        return;
    os << role << " bytes " << getAddrRange().size()
       << " hash 0x" << std::hex << hash << std::dec
       << " status " << (ok ? "OK" : "FAIL") << "\n";
    os.flush();
    os.close();
}

void
SimpleMemory::pollTxCutoverReady()
{
    if (!enableLogTx || txCutoverStarted || !txTriggerSeen) {
        return;
    }

    if (!AtomicSimpleCPU::migrationTxCutoverFrozen()) {
        if (!txCutoverCheckEvent.scheduled()) {
            schedule(txCutoverCheckEvent, curTick() + 1000);
        }
        return;
    }

    DPRINTF(m0ngMig,
            "[SimpleMemory Sender] TX CPUs frozen: emit cutover barrier and full-memory hash\n");

    if (logFd != -1) {
        ::fsync(logFd);
        writeBarrier();
        writeFullHashRecord();
        ::fsync(logFd);
    }

    if (!AtomicSimpleCPU::commitTxSnapshotAfterBarrier()) {
        DPRINTF(m0ngMig,
                "[SimpleMemory Sender] TX snapshot not published yet; retry cutover publish check\n");
        if (!txCutoverCheckEvent.scheduled()) {
            schedule(txCutoverCheckEvent, curTick() + 1000);
        }
        return;
    }

    DPRINTF(m0ngMig,
            "[SimpleMemory Sender] TX snapshot+memory hash published after barrier; sender cutover closed\n");

    txCutoverStarted = true;

    if (txCutoverCheckEvent.scheduled()) {
        deschedule(txCutoverCheckEvent);
    }
}

void
SimpleMemory::finishRxCutover()
{
    if (!blocked)
        return;

    if (!rxBarrierSeen || rxAppliedSeq < rxBarrierSeq || !rxHashSeen) {
        if (!rxLogPollEvent.scheduled()) {
            schedule(rxLogPollEvent, curTick() + 1000);
        }
        return;
    }

    rxVerifiedFullHash = computeFullMemoryHash();
    const bool ok = (rxVerifiedFullHash == rxExpectedFullHash);
    appendMemoryHashResult("RXHASH", rxVerifiedFullHash, ok);

    DPRINTF(m0ngMig,
            "[SimpleMemory Receiver] Cutover complete: barrier_seq=%llu applied_seq=%llu tx_hash=%#llx rx_hash=%#llx status=%s\n",
            (unsigned long long)rxBarrierSeq,
            (unsigned long long)rxAppliedSeq,
            (unsigned long long)rxExpectedFullHash,
            (unsigned long long)rxVerifiedFullHash,
            ok ? "OK" : "FAIL");

    if (!ok) {
        panic("RX full-memory hash mismatch: expected=%#llx got=%#llx\n",
              (unsigned long long)rxExpectedFullHash,
              (unsigned long long)rxVerifiedFullHash);
    }

    blocked = false;
    AtomicSimpleCPU::notifyRxMemoryReady();

    if (logEvent) {
        pollQueue.remove(logEvent);
    }
    if (triggerEvent) {
        pollQueue.remove(triggerEvent);
    }
    if (rxLogPollEvent.scheduled()) {
        deschedule(rxLogPollEvent);
    }

    if (retryReq && !isBusy) {
        retryReq = false;
        port.sendRetryReq();
    }
}
/*
    Until Here
*/


/*
    Fixed by m0ng
*/
// This is for RX
void 
SimpleMemory::startLogWatch() {
    ensureWatchFileExists(logPath);

    // inotify fd
    logInotifyFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (logInotifyFd < 0) {
        perror("SimpleMemory::startLogWatch: inotify_init1");
        fatal("Failed to create inotify fd for %s\n", logPath.c_str());
    }

    // 수정 이벤트 감시
    logWatchFd = inotify_add_watch(logInotifyFd, logPath.c_str(), IN_MODIFY);
    if (logWatchFd < 0) {
        perror("SimpleMemory::startLogWatch: inotify_add_watch");
        fatal("Failed to watch log file %s\n", logPath.c_str());
    }

    // 읽기용 파일 열기
    logFileFd = ::open(logPath.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (logFileFd < 0) {
        perror("SimpleMemory::startLogWatch: open");
        fatal("Failed to open log file %s for RX\n", logPath.c_str());
    }

    // IMPORTANT:
    // run 순서가 switch -> link0(A) -> link1(B)이면 receiver가 시작하기 전에
    // sender가 이미 log prefix를 써 둔 상태일 수 있다. EOF tail에서 시작하면
    // 이 prefix를 전부 놓치고, B는 불완전한 메모리 이미지로 unblocking 된다.
    // 따라서 BOF부터 읽고, 기존 내용을 즉시 한 번 drain한다.
    logOffset = ::lseek(logFileFd, 0, SEEK_SET);
    if (logOffset < 0) {
        logOffset = 0;
    }

    readAppendedLines();

    // PollEvent 등록 
    logEvent = new LogEvent(this);
    pollQueue.schedule(logEvent);
}

void 
SimpleMemory::onLogReadable(int revent) {

    if ( !(revent & POLLIN) )
    {
        return;
    }

    // inotify 이벤트 비우기 (여러 개 있을 수 있으므로 EAGAIN까지 반복)
    for ( ;; ) 
    {
        char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
        ssize_t n = ::read( logInotifyFd, buf, sizeof(buf) );
        if (n <= 0) 
        {
            break;
        }

        for (char* p = buf; p < buf + n; ) 
        {
            auto* ev = reinterpret_cast<inotify_event*>(p);
            if (ev->mask & IN_MODIFY) 
            {
                readAppendedLines();
            }
            p += sizeof(inotify_event) + ev->len;
        }
    }
}

void SimpleMemory::readAppendedLines() {
    
    if (logFileFd < 0) 
    {
        return;
    }

    std::string newData;
    char buf[1024];

    for ( ;; ) 
    {
        ssize_t n = ::read(logFileFd, buf, sizeof(buf));
        if (n > 0) 
        {
            newData.append(buf, n);
            logOffset += n;
        } else 
        {
            break;
        }
    }
    if (newData.empty()) 
    {
        return;
    }

    // 이전 꼬리와 합치기
    std::string combined = partialLineBuffer + newData;
    partialLineBuffer.clear();

    // 완성 라인 처리
    size_t start = 0;
    while (true) 
    {
        size_t pos = combined.find('\n', start);
        if (pos == std::string::npos) 
        {
            break;
        }
        std::string line = combined.substr(start, pos - start);
        start = pos + 1;
        if ( !line.empty() )
        {
            handleLine(line);
        }
    }

    // 마지막 미완 라인 보관
    if (start < combined.size())
    {
        partialLineBuffer.assign(combined.data() + start,
                                 combined.size() - start);
    }
}

void
SimpleMemory::pollRxLogProgress()
{
    if (!enableLogRx || !blocked) {
        return;
    }

    readAppendedLines();

    if (blocked && rxBarrierSeen && rxAppliedSeq >= rxBarrierSeq && rxHashSeen) {
        finishRxCutover();
    }

    if (blocked && !rxLogPollEvent.scheduled()) {
        schedule(rxLogPollEvent, curTick() + 1000);
    }
}

void 
SimpleMemory::handleLine(const std::string &line) 
{
    std::istringstream iss(line);
    std::string tag;
    if (!(iss >> tag))
        return;

    if (tag == "W") {
        std::string seqStr, addrStr, sizeStr, hexStr;
        if (!(iss >> seqStr >> addrStr >> sizeStr >> hexStr))
            return;

        uint64_t seq = 0;
        Addr addr = 0;
        unsigned size = 0;
        try {
            size_t idx = 0;
            seq = std::stoull(seqStr, &idx, 10);
            if (idx != seqStr.size())
                return;
            idx = 0;
            addr = static_cast<Addr>(std::stoull(addrStr, &idx, 0));
            if (idx != addrStr.size())
                return;
            idx = 0;
            size = static_cast<unsigned>(std::stoul(sizeStr, &idx, 10));
            if (idx != sizeStr.size())
                return;
        } catch (...) {
            return;
        }

        auto bytes = hexToBytes(hexStr, size);
        applyWrite(addr, bytes);
        rxAppliedSeq = std::max(rxAppliedSeq, seq);

        if (rxBarrierSeen && rxAppliedSeq >= rxBarrierSeq)
            finishRxCutover();
        return;
    }

    if (tag == "B") {
        std::string seqStr;
        if (!(iss >> seqStr))
            return;

        try {
            size_t idx = 0;
            rxBarrierSeq = std::stoull(seqStr, &idx, 10);
            if (idx != seqStr.size())
                return;
        } catch (...) {
            return;
        }

        rxBarrierSeen = true;
        rxTriggerSeen = true;
        DPRINTF(m0ngMig,
                "[SimpleMemory Receiver] Observed cutover barrier seq=%llu (applied=%llu trigger=%u)\n",
                (unsigned long long)rxBarrierSeq,
                (unsigned long long)rxAppliedSeq,
                rxTriggerSeen ? 1 : 0);

        if (rxAppliedSeq >= rxBarrierSeq && rxHashSeen)
            finishRxCutover();
        return;
    }

    if (tag == "H") {
        std::string seqStr, bytesStr, hashStr;
        if (!(iss >> seqStr >> bytesStr >> hashStr))
            return;

        uint64_t seq = 0, bytes = 0, hash = 0;
        if (!parseUnsigned(seqStr, seq) || !parseUnsigned(bytesStr, bytes) ||
            !parseUnsigned(hashStr, hash)) {
            return;
        }

        rxBarrierSeq = std::max(rxBarrierSeq, seq);
        rxExpectedFullHash = hash;
        rxHashBytes = bytes;
        rxHashSeen = true;

        if (rxBarrierSeen && rxAppliedSeq >= rxBarrierSeq) {
            finishRxCutover();
        }
        return;
    }

    // Backward-compatible legacy record: "0xADDR SIZE HEX"
    std::string sizeStr, hexStr;
    if (!(iss >> sizeStr >> hexStr))
        return;

    uint64_t addr = 0;
    unsigned size = 0;
    try {
        size_t idx = 0;
        addr = std::stoull(tag, &idx, 0);
        if (idx != tag.size())
            return;
        idx = 0;
        size = static_cast<unsigned>(std::stoul(sizeStr, &idx, 10));
        if (idx != sizeStr.size())
            return;
    } catch (...) {
        return;
    }

    auto bytes = hexToBytes(hexStr, size);
    applyWrite(addr, bytes);
}

void
SimpleMemory::applyWrite(Addr addr, const std::vector<uint8_t>& bytes)
{
    if (bytes.empty())
        return;

    // functional write 요청 생성
    RequestPtr req = std::make_shared<Request>(
        addr, bytes.size(), 0, Request::funcRequestorId);

    Packet pkt(req, MemCmd::WriteReq);
    // 패킷 데이터 버퍼를 내부에서 관리하게 함
    pkt.dataDynamic(new uint8_t[bytes.size()]);
    std::memcpy(pkt.getPtr<uint8_t>(), bytes.data(), bytes.size());


    // JUST for DEBUG
    const uint8_t* dptr = pkt.getConstPtr<uint8_t>();
    unsigned dlen = pkt.getSize();
    uint64_t addrs = pkt.getAddr();

    std::ostringstream oss;
    for ( unsigned i = 0; i < dlen; i++ ) {
        oss << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(dptr[i]);
    }
    DPRINTF( m0ngMemCtrl, "[RECEIVER] addr=0x%llx size=%u data=%s\n", addrs, dlen, oss.str().c_str() );

    functionalAccess(&pkt);
    noteTouchedPages(rxTouchedPages, addr, bytes.size());
}
/*
    Until Here
*/


/*
    Fixed by m0ng
*/
// This is for Trigger
void 
SimpleMemory::initMigPoll() {

    ensureWatchFileExists(triPath);

    // inotify fd
    triIfd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (triIfd < 0) {
        perror("SimpleMemory::initMigPoll: inotify_init1");
        fatal("Failed to create trigger inotify fd for %s\n", triPath.c_str());
    }

    // 수정 이벤트 감시
    triWfd = inotify_add_watch(triIfd, triPath.c_str(), IN_MODIFY);
    if (triWfd < 0) {
        perror("SimpleMemory::initMigPoll: inotify_add_watch");
        fatal("Failed to watch trigger file %s\n", triPath.c_str());
    }

    // 읽기용 파일 열기
    triFfd = ::open(triPath.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (triFfd < 0) {
        perror("SimpleMemory::initMigPoll: open");
        fatal("Failed to open trigger file %s\n", triPath.c_str());
    }

    // EOF부터 tail 시작
    triOff = ::lseek(triFfd, 0, SEEK_END);
    if (triOff < 0) triOff = 0;

    // PollEvent 등록 
    triggerEvent = new TriggerEvent(this);
    pollQueue.schedule(triggerEvent);

    DPRINTF( m0ngMig, "[SimpleMemory M0NG] process enableLogTx: %u || enableLogRx: %u || tripath: %s\n", enableLogTx, enableLogRx, triPath.c_str());
}

void 
SimpleMemory::readTriFdTx(int revent) {
    if (!(revent & POLLIN))
        return;

    drainInotifyFd(triIfd);

    txTriggerSeen = true;

    DPRINTF(m0ngMig,
            "[SimpleMemory Sender] Trigger: wait until TX CPUs are frozen, then emit cutover barrier\n");

    pollTxCutoverReady();
}

void 
SimpleMemory::readTriFdRx(int revent) {
    if (!(revent & POLLIN))
        return;

    drainInotifyFd(triIfd);

    DPRINTF(m0ngMig,
            "[SimpleMemory Receiver] Trigger: wait for cutover barrier, then unblock memory\n");

    rxTriggerSeen = true;

    // Consume any final bytes appended before the trigger was raised.
    readAppendedLines();

    if (rxBarrierSeen && rxAppliedSeq >= rxBarrierSeq && rxHashSeen) {
        finishRxCutover();
    }
}
/*
    Until Here
*/


} // namespace memory
} // namespace gem5
