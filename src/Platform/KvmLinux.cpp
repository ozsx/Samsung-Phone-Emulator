#include "Hvf.hpp"
#include "KvmVcpu.hpp"
#include "Arm32Hvf.hpp"
#include "Camera.hpp"
#include "Clock.hpp"
#include "ClockController.hpp"
#include "Gic.hpp"
#include "Exception.hpp"
#include "Glink.hpp"
#include "Gpu.hpp"
#include "Irq.hpp"
#include "Kdp.hpp"
#include "Log.hpp"
#include "Mdss.hpp"
#include "Memory.hpp"
#include "Mmio.hpp"
#include "Mmu.hpp"
#include "Psci.hpp"
#include "Qca6490.hpp"
#include "Rkp.hpp"
#include "Scm.hpp"
#include "SocMap.hpp"
#include "Touchscreen.hpp"
#include "Ufs.hpp"
#include "UsbHost.hpp"
#include "Video.hpp"
#include "Wlan.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{
constexpr Types::U64 REDISTRIBUTOR_BASE = 0x30000000ull;
constexpr unsigned IPA_BITS = 36;
const int KICK_SIGNAL = SIGRTMIN + 4;
int kvmFd = -1, vmFd = -1, gicFd = -1;
Types::U32 coreCount;
size_t runBytes;
std::mutex deviceMutex;
std::atomic<bool> stopping{false}, failed{false};
std::atomic<bool> changingSlots{false};
char errorText[512];
Types::U64 kernelOffset;
bool returnsReady;
bool kernelOffsetKnown;
struct FeatureRead { Types::U64 offset; unsigned destination; bool bootOnly; };
std::vector<FeatureRead> featureReads;
Types::U64 counterOrigin;
struct sigaction previousKick;
bool signalInstalled;
struct NativeCore
{
    KvmVcpu cpu;
    std::thread thread;
    std::atomic<bool> inGuest{false};
    bool started = false;
};
NativeCore cores[Types::NUM_CORES];
struct Slot { Types::U64 base, size; bool writable; unsigned id = ~0u; };
std::vector<Slot> slots;
unsigned maxSlots;
alignas(4096) Types::U32 epssPages[SocMap::EPSS_SIZE / 4];
bool mappedEpss = false;
std::mutex epssPageMutex;
std::atomic<Types::U64> exits{0}, mmioExits{0}, monitorExits{0}, fastReturns{0}, concurrentMmio{0};
std::atomic<Types::U64> illegalReturns{0}, asynchronousReturns{0};

bool Fail(const char* operation)
{
    // Only the first failing caller publishes the error. Some device regions
    // support concurrent access outside deviceMutex, just as on macOS.
    if (!failed.exchange(true))
    {
        std::snprintf(errorText, sizeof(errorText), "%s: %s", operation, std::strerror(errno));
        std::fprintf(stderr, "kvm: %s\n", errorText);
    }
    stopping.store(true);
    return false;
}
bool Check(int result, const char* operation) { return result >= 0 || Fail(operation); }
void StoreEpssWord(Types::U64 offset, Types::U32 value)
{
    std::atomic_ref<Types::U32>(epssPages[offset / 4]).store(value, std::memory_order_relaxed);
}
Types::U32 ReadEpssWord(Types::U64 offset)
{
    Types::Status status = Types::Status::Ok;
    return Mmio::Read(SocMap::EPSS_BASE + offset, Types::AccessSize::Word, status);
}
void RefreshEpssCountersLocked()
{
    for (unsigned domain = 0; domain < ClockController::EPSS_DOMAIN_COUNT; ++domain)
    {
        const auto base = domain * ClockController::EPSS_DOMAIN_STRIDE;
        StoreEpssWord(base + ClockController::EPSS_REG_DOMAIN_STATE,
                      ReadEpssWord(base + ClockController::EPSS_REG_DOMAIN_STATE));
        StoreEpssWord(base + ClockController::EPSS_REG_PERF_STATE,
                      ReadEpssWord(base + ClockController::EPSS_REG_PERF_STATE));
        const auto cycles = ReadEpssWord(base + ClockController::EPSS_REG_CYCLE_COUNTER);
        for (unsigned i = 0; i < ClockController::EPSS_CYCLE_COUNTER_SLOTS; ++i)
            StoreEpssWord(base + ClockController::EPSS_REG_CYCLE_COUNTER + i * 4, cycles);
    }
}
void RefreshEpssCounters()
{
    if (!mappedEpss) return;
    std::unique_lock<std::mutex> lock(epssPageMutex, std::try_to_lock);
    if (lock.owns_lock()) RefreshEpssCountersLocked();
}
bool MapEpssPages()
{
    const auto* setting = std::getenv("DM2Q_KVM_MAPPED_EPSS");
    if (!setting || std::strcmp(setting, "0") == 0) return true;
    if (std::strcmp(setting, "1") != 0) { errno = EINVAL; return Fail("DM2Q_KVM_MAPPED_EPSS must be 0 or 1"); }
    if (maxSlots <= slots.size() + 1) { errno = ENOSPC; return Fail("reserve KVM EPSS slot"); }
    for (Types::U64 offset = 0; offset < SocMap::EPSS_SIZE; offset += 4)
        StoreEpssWord(offset, ReadEpssWord(offset));
    kvm_userspace_memory_region region = {};
    region.slot = maxSlots - 1;
    region.flags = KVM_MEM_READONLY;
    region.guest_phys_addr = SocMap::EPSS_BASE;
    region.memory_size = SocMap::EPSS_SIZE;
    region.userspace_addr = reinterpret_cast<Types::U64>(epssPages);
    if (!Check(ioctl(vmFd, KVM_SET_USER_MEMORY_REGION, &region), "map KVM EPSS read pages")) return false;
    --maxSlots; // Keep the auxiliary slot out of the RKP RAM-slot allocator.
    mappedEpss = true;
    LOG_INFO(Log::Category::Machine, "kvm: mapped EPSS read pages; register writes remain trapped");
    return true;
}
void KickHandler(int) {}
Types::U64 Counter()
{
    Types::U64 ticks;
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}
Types::U64 CoreReg(size_t offset, Types::U64 size = KVM_REG_SIZE_U64)
{
    return KVM_REG_ARM64 | KVM_REG_ARM_CORE | size | (offset / sizeof(__u32));
}
Types::U64 KvmSystemReg(unsigned reg) { return KVM_REG_ARM64 | KVM_REG_ARM64_SYSREG | KVM_REG_SIZE_U64 | reg; }
int OneReg(KvmVcpu* cpu, Types::U64 id, void* value, bool write)
{
    kvm_one_reg request = { id, reinterpret_cast<Types::U64>(value) };
    return ioctl(cpu->fd, write ? KVM_SET_ONE_REG : KVM_GET_ONE_REG, &request) < 0 ? errno : 0;
}
Types::U64 GeneralReg(unsigned reg)
{
    if (reg < 31) return CoreReg(offsetof(kvm_regs, regs.regs) + reg * 8);
    switch (reg)
    {
        case HV_REG_PC: return CoreReg(offsetof(kvm_regs, regs.pc));
        case HV_REG_CPSR: return CoreReg(offsetof(kvm_regs, regs.pstate));
        case HV_REG_FPCR: return CoreReg(offsetof(kvm_regs, fp_regs.fpcr), KVM_REG_SIZE_U32);
        case HV_REG_FPSR: return CoreReg(offsetof(kvm_regs, fp_regs.fpsr), KVM_REG_SIZE_U32);
        default: return 0;
    }
}
bool DeviceAttr(int fd, unsigned group, Types::U64 attr, void* value)
{
    kvm_device_attr request = {};
    request.group = group;
    request.attr = attr;
    request.addr = reinterpret_cast<Types::U64>(value);
    if (ioctl(fd, KVM_SET_DEVICE_ATTR, &request) == 0) return true;
    char operation[120];
    std::snprintf(operation, sizeof(operation), "configure KVM %s group %u attribute 0x%llx",
                  fd == vmFd ? "VM" : "GIC", group, static_cast<unsigned long long>(attr));
    return Fail(operation);
}
bool SetSlot(unsigned index, const Slot& slot)
{
    kvm_userspace_memory_region region = {};
    region.slot = index;
    region.flags = slot.writable ? 0 : KVM_MEM_READONLY;
    region.guest_phys_addr = slot.base;
    region.memory_size = slot.size;
    region.userspace_addr = slot.size ? reinterpret_cast<Types::U64>(Memory::HostPointer(slot.base)) : 0;
    return Check(ioctl(vmFd, KVM_SET_USER_MEMORY_REGION, &region), "map KVM RAM");
}
bool ProtectMemory(Types::U64 address, Types::U64 bytes, bool writable)
{
    if (!bytes || address % 4096 || bytes % 4096 || address + bytes < address) return false;
    const Types::U64 end = address + bytes;
    std::vector<Slot> next;
    Types::U64 covered = 0;
    for (const auto& slot : slots)
    {
        const auto lo = std::max(address, slot.base), hi = std::min(end, slot.base + slot.size);
        if (lo >= hi) { next.push_back(slot); continue; }
        covered += hi - lo;
        if (slot.writable == writable) { next.push_back(slot); continue; }
        if (slot.base < lo) next.push_back({slot.base, lo - slot.base, slot.writable});
        next.push_back({lo, hi - lo, writable});
        if (hi < slot.base + slot.size) next.push_back({hi, slot.base + slot.size - hi, slot.writable});
    }
    if (covered != bytes) return false;
    // Preserve boundaries after a page becomes writable again. Coalescing it
    // immediately into its neighbors would remove a large slot on the next
    // protection change and invalidate unrelated stage-2 translations.
    std::vector<Slot> merged = std::move(next);
    if (merged.size() > maxSlots)
    {
        std::vector<Slot> compact;
        for (const auto& slot : merged)
        {
            if (!compact.empty() && compact.back().base + compact.back().size == slot.base && compact.back().writable == slot.writable)
                compact.back().size += slot.size;
            else compact.push_back(slot);
        }
        merged = std::move(compact);
    }
    if (merged.size() > maxSlots) { errno = ENOSPC; return Fail("RKP exceeds KVM memory slot limit"); }
    bool changed = merged.size() != slots.size();
    if (!changed)
        for (unsigned i = 0; i < slots.size(); ++i)
            if (merged[i].base != slots[i].base || merged[i].size != slots[i].size || merged[i].writable != slots[i].writable)
            { changed = true; break; }
    if (!changed) return true;
    changingSlots.store(true);
    // Instruction fetches from a temporarily absent slot cause external aborts,
    // so all other vCPUs must leave KVM_RUN before replacing the slot layout.
    // deviceMutex prevents a stopped worker from entering again. Workers clear
    // inGuest before taking that mutex, allowing this barrier to hold it.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;)
    {
        bool running = false;
        for (unsigned i = 0; i < coreCount; ++i)
            if (cores[i].inGuest.load())
            {
                running = true;
                const int error = pthread_kill(cores[i].thread.native_handle(), KICK_SIGNAL);
                if (error) { errno = error; return Fail("stop KVM vCPU for RAM protection"); }
            }
        if (!running) break;
        if (std::chrono::steady_clock::now() >= deadline)
        { errno = ETIMEDOUT; return Fail("wait for KVM RAM protection barrier"); }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    // Retain stable slot IDs and existing stage-2 mappings wherever possible.
    // Removing every slot here would fault the entire working set back in for
    // each protected page-directory update during Android process startup.
    std::vector<bool> retained(maxSlots, false);
    for (auto& nextSlot : merged)
    {
        nextSlot.id = ~0u;
        for (const auto& old : slots)
            if (old.base == nextSlot.base && old.size == nextSlot.size)
            { nextSlot.id = old.id; retained[old.id] = true; break; }
    }
    for (const auto& old : slots)
        if (!retained[old.id] && !SetSlot(old.id, {0,0,true})) return false;
    auto used = retained;
    for (auto& nextSlot : merged)
    {
        bool update = true;
        if (nextSlot.id == ~0u)
        {
            nextSlot.id = std::find(used.begin(), used.end(), false) - used.begin();
            used[nextSlot.id] = true;
        }
        else
            for (const auto& old : slots)
                if (old.id == nextSlot.id)
                {
                    update = old.writable != nextSlot.writable;
                    // KVM does not allow READONLY to change on an existing
                    // slot. Recreate this small slot while all vCPUs are out.
                    if (update && !SetSlot(old.id, {0,0,true})) return false;
                    break;
                }
        if (update && !SetSlot(nextSlot.id, nextSlot)) return false;
    }
    slots = std::move(merged);
    changingSlots.store(false);
    return true;
}
void Interrupt(void*, Types::U32 core, Types::U32 interrupt, bool level)
{
    kvm_irq_level line = {};
    const unsigned kind = core == Irq::SHARED_CORE ? KVM_ARM_IRQ_TYPE_SPI : KVM_ARM_IRQ_TYPE_PPI;
    line.irq = (kind << KVM_ARM_IRQ_TYPE_SHIFT) | interrupt;
    if (core != Irq::SHARED_CORE) line.irq |= core << KVM_ARM_IRQ_VCPU_SHIFT;
    line.level = level;
    Check(ioctl(vmFd, KVM_IRQ_LINE, &line), "inject KVM interrupt");
}
bool SyncRegisters(unsigned index, bool write, unsigned count = 31)
{
    auto& cpu = cores[index].cpu;
    auto& core = Machine::CoreAt(index);
    for (unsigned reg = 0; reg < count; ++reg)
    {
        const int result = write ? hv_vcpu_set_reg(&cpu, reg, core.x[reg]) : hv_vcpu_get_reg(&cpu, reg, &core.x[reg]);
        if (result) { errno = result; return Fail("synchronize KVM registers"); }
    }
    if (!write)
    {
        Types::U64 pstate = 0;
        if (hv_vcpu_get_reg(&cpu, HV_REG_PC, &core.pc) || hv_vcpu_get_reg(&cpu, HV_REG_CPSR, &pstate)) return Fail("read KVM PC/PSTATE");
        core.currentEl = (pstate >> 2) & 3;
        core.spSel = pstate & 1;
        Exception::ApplyPstate(core, pstate);
    }
    return true;
}
bool FilterKernelReturns(KvmVcpu& cpu)
{
    if (cpu.returnsFiltered) return true;
    const auto& boot = Machine::Boot();
    const auto* words = static_cast<const Types::U32*>(Memory::ResolveHost(boot.loadAddress, boot.imageBytes));
    if (!words) { errno = EFAULT; return Fail("read kernel return sequences"); }
    bool application[2] = {};
    unsigned found = 0;
    for (unsigned i = 0; i < 2; ++i)
    {
        if (!cpu.debug.arch.dbg_bcr[i]) continue;
        const auto offset = cpu.debug.arch.dbg_bvr[i + 2] - kernelOffset - boot.loadAddress;
        if (offset >= boot.imageBytes || offset % 4) continue;
        // kernel_exit 0 restores the application's stack with MSR SP_EL0,X23.
        // kernel_exit 1 returns to 64-bit kernel code and needs no interceptor.
        const auto end = offset / 4;
        const auto begin = end > 64 ? end - 64 : 0;
        for (auto j = begin; j < end; ++j)
            if (words[j] == 0xd5184117) application[i] = true;
        found += application[i];
    }
    if (found != 1)
    { errno = ENOTSUP; return Fail("kernel application return was not recognized for ARM32 interpretation"); }
    for (unsigned i = 0; i < 2; ++i)
        if (application[i])
        {
            cpu.applicationSlot = i;
            cpu.applicationReturn = cpu.debug.arch.dbg_bvr[i];
        }
        else
        {
            cpu.debug.arch.dbg_bcr[i] = 0;
            cpu.debug.arch.dbg_bcr[i + 2] = 0;
            cpu.compatFeatureSlot = i + 2;
        }
    if (!Check(ioctl(cpu.fd, KVM_SET_GUEST_DEBUG, &cpu.debug), "intercept application returns only")) return false;
    cpu.returnsFiltered = true;
    return true;
}
bool ConfigureFeatureReads(KvmVcpu& cpu)
{
    if (!cpu.emulatePfr0 || !kernelOffsetKnown) return true;
    if (featureReads.empty())
    {
        const auto& boot = Machine::Boot();
        const auto* words = static_cast<const Types::U32*>(Memory::ResolveHost(boot.loadAddress, boot.imageBytes));
        if (!words) { errno = EFAULT; return Fail("read kernel CPU feature probes"); }
        for (Types::U64 i = 0; i + 2 < boot.imageBytes / 4; ++i)
        {
            if ((words[i] & ~31u) != 0xd5380400u) continue;
            const unsigned destination = words[i] & 31;
            // cpuinfo_store_cpu and the kernel's encoded-register reader.
            const bool store = (words[i + 1] & 0xffc0001fu) == (0xf9000000u | destination) &&
                               (words[i + 2] & ~31u) == 0xd5380420u;
            const bool encodedRead = (words[i + 1] & 0xfc000000u) == 0x14000000u;
            const bool compat = words[i + 1] == (0x92400c00u | (destination << 5) | destination) &&
                                words[i + 2] == (0xf100081fu | (destination << 5));
            if (store || encodedRead || compat) featureReads.push_back({i * 4, destination, compat});
        }
        if (featureReads.size() != 3 ||
            std::count_if(featureReads.begin(), featureReads.end(), [](const auto& site) { return site.bootOnly; }) != 1)
        { errno = ENOTSUP; return Fail("kernel CPU feature probes were not recognized for ARM32 interpretation"); }
        std::stable_partition(featureReads.begin(), featureReads.end(), [](const auto& site) { return !site.bootOnly; });
    }
    bool changed = false;
    for (unsigned i = 0; i < featureReads.size(); ++i)
    {
        // The compat HWCAP probe runs during boot, before the first return
        // to userspace. Its slot is subsequently used for exception entry.
        if (i == 2 && cpu.illegalReturnReady) continue;
        const unsigned slot = i < 2 ? 4 + i : cpu.compatFeatureSlot;
        if (slot == ~0u) continue;
        const auto address = Machine::Boot().loadAddress + kernelOffset + featureReads[i].offset;
        // Arm32Hvf temporarily borrows slot 4 for exception-entry state.
        if (cpu.debug.arch.dbg_bcr[slot] && cpu.debug.arch.dbg_bvr[slot] != cpu.featureAddresses[i]) continue;
        if (cpu.debug.arch.dbg_bcr[slot] != 0x1e7 || cpu.debug.arch.dbg_bvr[slot] != address)
        {
            cpu.debug.arch.dbg_bvr[slot] = address;
            cpu.debug.arch.dbg_bcr[slot] = 0x1e7;
            cpu.featureAddresses[i] = address;
            changed = true;
        }
    }
    return !changed || Check(ioctl(cpu.fd, KVM_SET_GUEST_DEBUG, &cpu.debug), "configure ARM32 CPU feature probes");
}
bool HandleFeatureRead(KvmVcpu& cpu, Types::U64 pc)
{
    if (!cpu.emulatePfr0) return false;
    for (const auto& site : featureReads)
        if (pc == Machine::Boot().loadAddress + kernelOffset + site.offset)
        {
            int error = site.destination != 31 ? hv_vcpu_set_reg(&cpu, site.destination, cpu.pfr0Override) : 0;
            if (!error) error = hv_vcpu_set_reg(&cpu, HV_REG_PC, pc + 4);
            if (error) { errno = error; Fail("emulate ARM32 CPU feature read"); }
            return true;
        }
    return false;
}
bool SelectIllegalReturn(KvmVcpu& cpu)
{
    Types::U64 vector = 0;
    int error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_VBAR_EL1, &vector);
    if (error) { errno = error; return Fail("read ARM32 fallback vector"); }
    const auto& boot = Machine::Boot();
    const auto vectorOffset = vector - kernelOffset - boot.loadAddress;
    Types::Status status = Types::Status::Ok;
    auto previous = cpu.applicationReturn - kernelOffset - 4;
    auto instruction = static_cast<Types::U32>(Memory::ReadPhys(previous, Types::AccessSize::Word, status));
    if (instruction == 0xd503201f)
        instruction = static_cast<Types::U32>(Memory::ReadPhys(previous - 4, Types::AccessSize::Word, status));
    const unsigned frame = (instruction >> 10) & 0xfff;
    if (!Types::IsOk(status) || (instruction & 0xffc003ffu) != 0x910003ffu ||
        frame < 272 || frame > 4096 || vectorOffset >= boot.imageBytes || boot.imageBytes - vectorOffset < 0x384)
    { errno = ENOTSUP; return Fail("kernel ARM32 fallback frame or vector was not recognized"); }
    cpu.returnFrameBytes = frame;
    cpu.illegalVector = vector + 0x200;
    for (unsigned i = 0; i < 4; ++i)
    {
        cpu.debug.arch.dbg_bvr[i] = cpu.illegalVector + i * 0x80;
        cpu.debug.arch.dbg_bcr[i] = 0x1e7;
    }
    if (!Check(ioctl(cpu.fd, KVM_SET_GUEST_DEBUG, &cpu.debug), "select ARM32 illegal-return fallback")) return false;
    cpu.illegalReturnReady = true;
    return true;
}
bool HandleApplicationReturn(KvmVcpu& cpu, CpuState::Core& core, Types::U64 pc)
{
    unsigned stateSlot = ~0u;
    Types::U64 saved = 0;
    for (unsigned i = 0; i < 2; ++i)
        if (cpu.debug.arch.dbg_bcr[i + 2] && cpu.debug.arch.dbg_bvr[i + 2] == pc)
        {
            stateSlot = i;
            const int error = hv_vcpu_get_reg(&cpu, HV_REG_X22, &saved);
            if (error) { errno = error; return Fail("read application return mode"); }
            break;
    }
    if (!Arm32Hvf::HandleReturn(&cpu, core)) return false;
    if (cpu.emulatePfr0 && !cpu.illegalReturnReady && pc == cpu.applicationReturn)
        return SelectIllegalReturn(cpu);
    if (stateSlot != ~0u)
    {
        // The SPSR write tells us the next execution mode. AArch64 returns
        // can execute ERET directly; ARM32 returns must enter the interpreter.
        const Types::U64 control = ((cpu.emulatePfr0 && !cpu.illegalReturnReady) || (saved & 0x10)) ? 0x1e7 : 0;
        if (cpu.debug.arch.dbg_bcr[stateSlot] != control)
        {
            cpu.debug.arch.dbg_bcr[stateSlot] = control;
            if (!Check(ioctl(cpu.fd, KVM_SET_GUEST_DEBUG, &cpu.debug), "select ARM32 exception return")) return false;
        }
    }
    return true;
}
bool StepGuestVector(KvmVcpu& cpu)
{
    // Linux starts these vectors with SUB SP,SP,#frame_size. Emulating that
    // register-only instruction avoids a second KVM exit on every timer IRQ.
    const auto pc = cpu.illegalVector + cpu.vectorSlot * 0x80;
    Types::Status status = Types::Status::Ok;
    const auto instruction = static_cast<Types::U32>(Memory::ReadPhys(pc - kernelOffset, Types::AccessSize::Word, status));
    if (Types::IsOk(status) && (instruction & 0xffc003ffu) == 0xd10003ffu)
    {
        Types::U64 stack = 0;
        int error = OneReg(&cpu, CoreReg(offsetof(kvm_regs, sp_el1)), &stack, false);
        stack -= (instruction >> 10) & 0xfff;
        if (!error) error = OneReg(&cpu, CoreReg(offsetof(kvm_regs, sp_el1)), &stack, true);
        if (!error) error = hv_vcpu_set_reg(&cpu, HV_REG_PC, pc + 4);
        if (error) { errno = error; return Fail("advance guest exception vector"); }
        return true;
    }
    // Unrelated synchronous exceptions still belong to the guest. Execute
    // the vector's first instruction, then restore the interception point.
    cpu.debug.arch.dbg_bcr[cpu.vectorSlot] = 0;
    cpu.debug.control |= KVM_GUESTDBG_SINGLESTEP;
    cpu.vectorStepping = true;
    return Check(ioctl(cpu.fd, KVM_SET_GUEST_DEBUG, &cpu.debug), "step guest exception vector");
}
bool HandleIllegalVector(unsigned index, bool synchronous)
{
    auto& cpu = cores[index].cpu;
    auto& core = Machine::CoreAt(index);
    Types::U64 syndrome = 0, saved = 0, target = 0;
    int error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_ESR_EL1, &syndrome);
    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_SPSR_EL1, &saved);
    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_ELR_EL1, &target);
    if (error) { errno = error; return Fail("read illegal-return exception"); }
    const auto ec = syndrome >> 26;
    static const bool trace = std::getenv("DM2Q_KVM_TRACE_VECTORS") != nullptr;
    static unsigned traced[Types::NUM_CORES] = {};
    static unsigned illegalTraced[Types::NUM_CORES] = {};
    if (trace && (traced[index]++ < 16 ||
                  (((saved & (1u << 20)) || target <= 0xffffffff) && illegalTraced[index]++ < 16)))
        std::fprintf(stderr, "kvm vector core=%u sync=%u ESR=%llx SPSR=%llx ELR=%llx frame=%llu\n",
                     index, synchronous, (unsigned long long)syndrome, (unsigned long long)saved,
                     (unsigned long long)target, (unsigned long long)cpu.returnFrameBytes);
    // Unsupported ARM32 ERET preserves EL1h and sets IL. Instruction fetch
    // can fault before the illegal-state exception: Linux's user mappings
    // are not executable at EL1, and Thumb can also fault on PC alignment.
    // Validate the original user return frame before interpreting any case.
    // An IRQ/FIQ/SError can take priority over the first instruction fetch
    // after an illegal ERET. ESR does not describe asynchronous exceptions.
    if ((synchronous && ec != 0xe && ec != 0x21 && ec != 0x22) ||
        !(saved & (1u << 20)) || target > 0xffffffff)
        return StepGuestVector(cpu);
    Types::U64 stack = 0, pstate = 0;
    Mmu::Context context = {};
    error = OneReg(&cpu, CoreReg(offsetof(kvm_regs, sp_el1)), &stack, false);
    if (!error) error = hv_vcpu_get_reg(&cpu, HV_REG_CPSR, &pstate);
    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TTBR0_EL1, &context.ttbr0);
    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TTBR1_EL1, &context.ttbr1);
    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TCR_EL1, &context.tcr);
    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_MAIR_EL1, &context.mair);
    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_SCTLR_EL1, &context.sctlr);
    if (error) { errno = error; return Fail("read ARM32 return-frame context"); }
    if (stack < cpu.returnFrameBytes) return StepGuestVector(cpu);
    context.enabled = context.sctlr & 1;
    context.regime = Mmu::REGIME_TWO_RANGES;
    context.asid = ((context.tcr & (1ull << 22)) ? context.ttbr1 : context.ttbr0) >> 48;
    Mmu::SetMonitorContext(index, context);
    core.currentEl = (pstate >> 2) & 3;
    core.spSel = pstate & 1;
    Exception::ApplyPstate(core, pstate);
    Mmu::TranslationResult translated = {};
    Mmu::FaultInfo fault = {};
    // Linux pt_regs places PC and PSTATE after X0..X30 and SP. The frame
    // remains below SP after kernel_exit has restored the application state.
    Types::U64 frame[2] = {};
    auto status = Mmu::TranslateCoherent(core, stack - cpu.returnFrameBytes + 256,
                                       Types::AccessType::Read, translated, fault);
    if (Types::IsOk(status)) status = Memory::ReadBlock(translated.physicalAddress, frame, sizeof(frame));
    static unsigned framesTraced[Types::NUM_CORES] = {};
    if (trace && framesTraced[index]++ < 16)
        std::fprintf(stderr, "kvm frame core=%u SP=%llx PC=%llx PSTATE=%llx valid=%u target=%llx\n",
                     index, (unsigned long long)stack, (unsigned long long)frame[0],
                     (unsigned long long)frame[1], Types::IsOk(status), (unsigned long long)target);
    if (!Types::IsOk(status) || frame[0] != target || (frame[1] & 31) != 0x10)
        return StepGuestVector(cpu);
    error = hv_vcpu_set_sys_reg(&cpu, HV_SYS_REG_SPSR_EL1, frame[1]);
    if (!error) error = hv_vcpu_set_reg(&cpu, HV_REG_PC, cpu.applicationReturn);
    if (error) { errno = error; return Fail("restore ARM32 return frame"); }
    ++illegalReturns;
    if (!synchronous) ++asynchronousReturns;
    if (!Arm32Hvf::HandleReturn(&cpu, core))
    { errno = ENOTSUP; return Fail(Arm32Hvf::LastError()); }
    return true;
}
bool StartCore(unsigned index)
{
    auto& cpu = cores[index].cpu;
    auto& core = Machine::CoreAt(index);
    if (!SyncRegisters(index, true)) return false;
    int result = hv_vcpu_set_reg(&cpu, HV_REG_PC, core.pc);
    if (!result) result = hv_vcpu_set_reg(&cpu, HV_REG_CPSR, 0x3c5);
    if (!result) result = hv_vcpu_set_sys_reg(&cpu, HV_SYS_REG_SCTLR_EL1, 0x30d00800);
    if (!result) result = hv_vcpu_set_sys_reg(&cpu, HV_SYS_REG_CPACR_EL1, 0x300000);
    if (result) { errno = result; return Fail("initialize KVM boot registers"); }
    core.exitRequest = 0;
    cores[index].started = true;
    return true;
}
bool MonitorCall(unsigned index)
{
    ++monitorExits;
    auto& cpu = cores[index].cpu;
    auto& core = Machine::CoreAt(index);
    Types::U64 requested = 0;
    const int error = hv_vcpu_get_reg(&cpu, HV_REG_X0, &requested);
    if (error) { errno = error; return Fail("read KVM monitor function"); }
    const auto function = static_cast<Types::U32>(requested);
    const unsigned synced = function == Rkp::FUNCTION_ID || function == Kdp::FUNCTION_ID ? 8 : 31;
    if (!SyncRegisters(index, false, synced)) return false;
    if (function == Rkp::FUNCTION_ID || function == Kdp::FUNCTION_ID)
    {
        Mmu::Context context = {};
        if (hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TTBR0_EL1, &context.ttbr0) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TTBR1_EL1, &context.ttbr1) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TCR_EL1, &context.tcr) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_MAIR_EL1, &context.mair) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_SCTLR_EL1, &context.sctlr)) return Fail("read KVM monitor MMU context");
        context.enabled = (context.sctlr & 1) != 0;
        context.regime = Mmu::REGIME_TWO_RANGES;
        context.asid = ((context.tcr & (1ull << 22)) ? context.ttbr1 : context.ttbr0) >> 48;
        Mmu::SetMonitorContext(index, context);
        if (Machine::ActiveConfig().interpretArm32 && !returnsReady)
        {
            Mmu::TranslationResult translated = {};
            Mmu::FaultInfo fault = {};
            if (Types::IsOk(Mmu::TranslateCoherent(core, core.pc, Types::AccessType::Execute, translated, fault)))
            {
                kernelOffset = core.pc - translated.physicalAddress;
                kernelOffsetKnown = true;
            }
        }
    }
    if (!Psci::Service(core) && !Scm::Service(core)) core.x[0] = ~Types::U64(0);
    if (function == Rkp::FUNCTION_ID && core.x[1] == Rkp::START && !core.x[0])
    {
        kernelOffset = core.x[3];
        kernelOffsetKnown = true;
        returnsReady = Machine::ActiveConfig().interpretArm32;
    }
    if (!SyncRegisters(index, true, synced)) return false;
    if (function == Psci::FN_SYSTEM_OFF || function == Psci::FN_SYSTEM_RESET) Hvf::RequestStop();
    // KVM has already advanced PC for both SMC and HVC exits.
    return true;
}
bool HandleNoSyndrome(unsigned index)
{
    auto& cpu = cores[index].cpu;
    auto& core = Machine::CoreAt(index);
    // Cache maintenance needs the execution context, but no general registers.
    if (!SyncRegisters(index, false, 0)) return false;
    const auto& boot = Machine::Boot();
    Types::U64 physical = core.pc - kernelOffset;
    Types::Status status = Types::Status::Ok;
    // RKP supplies the kernel image's linear VA-to-PA offset. Cache helpers
    // within that image need no page-table walk or MMU register ioctls.
    if (!kernelOffsetKnown || physical < boot.loadAddress || physical - boot.loadAddress >= boot.imageBytes)
    {
        Mmu::Context context = {};
        if (hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TTBR0_EL1, &context.ttbr0) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TTBR1_EL1, &context.ttbr1) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_TCR_EL1, &context.tcr) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_MAIR_EL1, &context.mair) ||
            hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_SCTLR_EL1, &context.sctlr)) return Fail("read KVM cache-maintenance MMU context");
        context.enabled = (context.sctlr & 1) != 0;
        context.regime = Mmu::REGIME_TWO_RANGES;
        Mmu::SetMonitorContext(index, context);
        Mmu::TranslationResult translated = {};
        Mmu::FaultInfo fault = {};
        status = Mmu::TranslateCoherent(core, core.pc, Types::AccessType::Execute, translated, fault);
        physical = translated.physicalAddress;
    }
    Types::U32 instruction = 0;
    if (Types::IsOk(status)) instruction = Memory::ReadPhys(physical, Types::AccessSize::Word, status);
    // KVM cannot decode cache operations against read-only slots into an MMIO
    // syndrome. The kernel's IC IVAU must still work on RKP-protected code.
    auto* host = static_cast<char*>(Memory::HostPointer(cpu.run->arm_nisv.fault_ipa));
    if (Types::IsOk(status) && host && core.currentEl == 1 && (instruction & ~31u) == 0xd50b7520u)
    {
        __builtin___clear_cache(host, host + 1);
        const int error = hv_vcpu_set_reg(&cpu, HV_REG_PC, core.pc + 4);
        if (!error) return true;
        errno = error; return Fail("advance KVM cache-maintenance PC");
    }
    char operation[160];
    std::snprintf(operation, sizeof(operation), "unsupported KVM operation 0x%08x at PC 0x%llx IPA 0x%llx",
                  instruction, static_cast<unsigned long long>(core.pc),
                  static_cast<unsigned long long>(cpu.run->arm_nisv.fault_ipa));
    errno = ENOTSUP;
    return Fail(operation);
}
bool HandleMmio(unsigned index)
{
    ++mmioExits;
    auto& mmio = cores[index].cpu.run->mmio;
    if (mmio.len != 1 && mmio.len != 2 && mmio.len != 4 && mmio.len != 8)
    { errno = EINVAL; return Fail("invalid KVM MMIO width"); }
    const auto size = static_cast<Types::AccessSize>(mmio.len);
    Types::U64 value = 0;
    Types::Status status = Types::Status::Ok;
    if (mmio.is_write) std::memcpy(&value, mmio.data, mmio.len);
    if (Memory::IsRam(mmio.phys_addr))
    {
        bool writable = false;
        for (const auto& slot : slots)
            if (mmio.phys_addr >= slot.base && mmio.phys_addr - slot.base <= slot.size - mmio.len) writable = slot.writable;
        if (!mmio.is_write) status = Memory::ReadBlock(mmio.phys_addr, mmio.data, mmio.len);
        else if (writable) status = Memory::WriteBlock(mmio.phys_addr, mmio.data, mmio.len);
        else if (!Rkp::WritePageDirectory(mmio.phys_addr, value, size) && !Rkp::WriteInstruction(mmio.phys_addr, value, size))
            status = Types::Status::Permission;
    }
    else if (mmio.is_write) Mmio::Write(mmio.phys_addr, value, size, status);
    else
    {
        value = Mmio::Read(mmio.phys_addr, size, status);
        std::memcpy(mmio.data, &value, mmio.len);
    }
    if (Types::IsOk(status))
    {
        if (mappedEpss && mmio.is_write && mmio.phys_addr >= SocMap::EPSS_BASE &&
            mmio.phys_addr - SocMap::EPSS_BASE < SocMap::EPSS_SIZE)
        {
            std::lock_guard<std::mutex> lock(epssPageMutex);
            const auto offset = mmio.phys_addr - SocMap::EPSS_BASE;
            for (auto word = offset & ~Types::U64(3); word < offset + mmio.len; word += 4)
                StoreEpssWord(word, ReadEpssWord(word));
            RefreshEpssCountersLocked();
        }
        return true;
    }
    errno = EFAULT;
    return Fail("unhandled KVM MMIO access");
}
void RunCore(unsigned index)
{
    pthread_setname_np(pthread_self(), "kvm-vcpu");
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, KICK_SIGNAL);
    sigset_t original;
    pthread_sigmask(SIG_BLOCK, &signals, &original);
    sigdelset(&original, KICK_SIGNAL);
    struct { __u32 length; unsigned char mask[8]; } runMask = {};
    runMask.length = sizeof(runMask.mask);
    std::memcpy(runMask.mask, &original, sizeof(runMask.mask));
    auto& native = cores[index];
    auto& cpu = native.cpu;
    std::unique_lock<std::mutex> lock(deviceMutex);
    if (!Check(ioctl(cpu.fd, KVM_SET_SIGNAL_MASK, &runMask), "configure KVM signal mask")) return;
    if (Machine::ActiveConfig().interpretArm32 && !Arm32Hvf::Enable(&cpu))
    { errno = ENOTSUP; Fail(Arm32Hvf::LastError()); return; }
    while (!stopping.load())
    {
        if (!Machine::CorePowered(index))
        {
            native.started = false;
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            lock.lock();
            continue;
        }
        if (!native.started && !StartCore(index)) break;
        if (Machine::ActiveConfig().interpretArm32 && returnsReady && !Arm32Hvf::ConfigureReturns(&cpu, kernelOffset))
        { errno = ENOTSUP; Fail(Arm32Hvf::LastError()); break; }
        if (Machine::ActiveConfig().interpretArm32 && returnsReady && !FilterKernelReturns(cpu)) break;
        if (!ConfigureFeatureReads(cpu)) break;
        // Keep the kick signal pending across the unlock-to-KVM_RUN window.
        // KVM_SET_SIGNAL_MASK atomically unmasks it only inside KVM_RUN.
        native.inGuest.store(true);
        lock.unlock();
        int ran = ioctl(cpu.fd, KVM_RUN, 0);
        int runError = errno;
        RefreshEpssCounters();
        bool returnFailed = false, mmioFailed = false;
        // Native exception returns only access this vCPU's registers and the
        // interceptor's thread-local state. Like the macOS backend, handle
        // them without serializing every syscall behind the device lock.
        // Keep inGuest set throughout this loop: RAM-layout changes request
        // quiescence and kick KVM_RUN before replacing any slot.
        while (ran >= 0 && !stopping.load() && !changingSlots.load())
        {
            if (cpu.run->exit_reason == KVM_EXIT_DEBUG && Machine::ActiveConfig().interpretArm32 &&
                (cpu.run->debug.arch.hsr >> 26) == 0x30)
            {
                Types::U64 pc = 0;
                if (hv_vcpu_get_reg(&cpu, HV_REG_PC, &pc) || !Arm32Hvf::IsReturnAddress(pc) ||
                    Arm32Hvf::WillInterpret(&cpu)) break;
                if (!HandleApplicationReturn(cpu, Machine::CoreAt(index), pc))
                { returnFailed = true; break; }
                ++fastReturns;
            }
            else if (cpu.run->exit_reason == KVM_EXIT_MMIO)
            {
                const auto* region = Mmio::Find(cpu.run->mmio.phys_addr);
                if (!region || !region->concurrent) break;
                if (!HandleMmio(index)) { mmioFailed = true; break; }
                ++concurrentMmio;
            }
            else break;
            ++exits;
            if (changingSlots.load() || stopping.load())
            { ran = -1; runError = EINTR; break; }
            ran = ioctl(cpu.fd, KVM_RUN, 0);
            runError = errno;
            RefreshEpssCounters();
        }
        native.inGuest.store(false);
        // KVM restores the blocked userspace mask before returning. Consume
        // the pending kick here; otherwise every subsequent KVM_RUN returns
        // EINTR immediately without executing another guest instruction.
        const timespec noWait = {};
        while (sigtimedwait(&signals, nullptr, &noWait) >= 0) {}
        lock.lock();
        if (mmioFailed) break;
        if (returnFailed) { errno = ENOTSUP; Fail(Arm32Hvf::LastError()); break; }
        if (ran < 0)
        {
            if (runError == EINTR || runError == EAGAIN) continue;
            Types::U64 pc = 0, pstate = 0;
            hv_vcpu_get_reg(&cpu, HV_REG_PC, &pc);
            hv_vcpu_get_reg(&cpu, HV_REG_CPSR, &pstate);
            char operation[160];
            std::snprintf(operation, sizeof(operation), "KVM_RUN core %u PC 0x%llx PSTATE 0x%llx",
                          index, static_cast<unsigned long long>(pc), static_cast<unsigned long long>(pstate));
            errno = runError; Fail(operation); break;
        }
        ++exits;
        switch (cpu.run->exit_reason)
        {
            case KVM_EXIT_MMIO: HandleMmio(index); break;
            case KVM_EXIT_HYPERCALL: MonitorCall(index); break;
            case KVM_EXIT_ARM_NISV: HandleNoSyndrome(index); break;
            case KVM_EXIT_INTR: break;
            case KVM_EXIT_DEBUG:
            {
                Types::U64 pc = 0;
                hv_vcpu_get_reg(&cpu, HV_REG_PC, &pc);
                if (cpu.vectorStepping)
                {
                    cpu.vectorStepping = false;
                    cpu.debug.control &= ~KVM_GUESTDBG_SINGLESTEP;
                    cpu.debug.arch.dbg_bcr[cpu.vectorSlot] = 0x1e7;
                    Check(ioctl(cpu.fd, KVM_SET_GUEST_DEBUG, &cpu.debug), "restore ARM32 fallback vector");
                    break;
                }
                if (cpu.illegalReturnReady && pc >= cpu.illegalVector &&
                    pc - cpu.illegalVector <= 0x180 && (pc - cpu.illegalVector) % 0x80 == 0)
                {
                    cpu.vectorSlot = (pc - cpu.illegalVector) / 0x80;
                    HandleIllegalVector(index, cpu.vectorSlot == 0);
                    break;
                }
                // Enabling hardware debugging also exits on guest BRK
                // instructions. Deliver those to the guest's exception vector
                // so kernel WARN/BUG handling retains its normal behavior.
                const Types::U64 syndrome = cpu.run->debug.arch.hsr;
                if ((syndrome >> 26) == 0x3c)
                {
                    Types::U64 state = 0, vector = 0;
                    int error = hv_vcpu_get_reg(&cpu, HV_REG_CPSR, &state);
                    if (!error) error = hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_VBAR_EL1, &vector);
                    const Types::U64 offset = (state & 15) == 0 ? 0x400 : (state & 1) ? 0x200 : 0;
                    if (!error) error = hv_vcpu_set_sys_reg(&cpu, HV_SYS_REG_ELR_EL1, pc);
                    if (!error) error = hv_vcpu_set_sys_reg(&cpu, HV_SYS_REG_SPSR_EL1, state);
                    if (!error) error = hv_vcpu_set_sys_reg(&cpu, HV_SYS_REG_ESR_EL1, syndrome);
                    if (!error) error = hv_vcpu_set_reg(&cpu, HV_REG_CPSR, 0x3c5);
                    if (!error) error = hv_vcpu_set_reg(&cpu, HV_REG_PC, vector + offset);
                    if (error) { errno = error; Fail("deliver guest BRK exception"); }
                    break;
                }
                if (HandleFeatureRead(cpu, pc)) break;
                if (Machine::ActiveConfig().interpretArm32 && Arm32Hvf::IsReturnAddress(pc))
                {
                    if (!HandleApplicationReturn(cpu, Machine::CoreAt(index), pc))
                    { errno = ENOTSUP; Fail(Arm32Hvf::LastError()); }
                }
                else
                {
                    char message[128];
                    std::snprintf(message, sizeof(message), "unhandled KVM debug exit PC 0x%llx ESR 0x%llx",
                                  static_cast<unsigned long long>(pc), static_cast<unsigned long long>(syndrome));
                    errno = ENOTSUP; Fail(message);
                }
                break;
            }
            case KVM_EXIT_SYSTEM_EVENT:
                if (cpu.run->system_event.type == KVM_SYSTEM_EVENT_SHUTDOWN || cpu.run->system_event.type == KVM_SYSTEM_EVENT_RESET)
                    Hvf::RequestStop();
                else { errno = ENOTSUP; Fail("unhandled KVM system event"); }
                break;
            default:
            {
                char message[100];
                std::snprintf(message, sizeof(message), "unhandled KVM exit %u", cpu.run->exit_reason);
                errno = ENOTSUP; Fail(message);
                break;
            }
        }
    }
    SyncRegisters(index, false);
    if (Machine::ActiveConfig().dumpOnStop)
    {
        auto& core = Machine::CoreAt(index);
        hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_ELR_EL1, &core.elr[1]);
        hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_ESR_EL1, &core.esr[1]);
        hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_SPSR_EL1, &core.spsr[1]);
        hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_FAR_EL1, &core.far[1]);
        hv_vcpu_get_sys_reg(&cpu, HV_SYS_REG_VBAR_EL1, &core.vbar[1]);
        OneReg(&cpu, CoreReg(offsetof(kvm_regs, regs.sp)), &core.sp[0], false);
        OneReg(&cpu, CoreReg(offsetof(kvm_regs, sp_el1)), &core.sp[1], false);
        Machine::DumpCore(index);
    }
    if (Machine::ActiveConfig().interpretArm32) Arm32Hvf::Report(index);
}
}

int hv_vcpu_get_reg(hv_vcpu_t cpu, hv_reg_t reg, Types::U64* value)
{
    *value = 0;
    const auto id = GeneralReg(reg);
    return id ? OneReg(cpu, id, value, false) : EINVAL;
}
int hv_vcpu_set_reg(hv_vcpu_t cpu, hv_reg_t reg, Types::U64 value)
{
    const auto id = GeneralReg(reg);
    return id ? OneReg(cpu, id, &value, true) : EINVAL;
}
int hv_vcpu_get_sys_reg(hv_vcpu_t cpu, hv_sys_reg_t reg, Types::U64* value)
{
    if (reg == HV_SYS_REG_ID_AA64PFR0_EL1 && cpu->emulatePfr0) { *value = cpu->pfr0Override; return 0; }
    if (reg == HV_SYS_REG_ELR_EL1) return OneReg(cpu, CoreReg(offsetof(kvm_regs, elr_el1)), value, false);
    if (reg == HV_SYS_REG_SPSR_EL1) return OneReg(cpu, CoreReg(offsetof(kvm_regs, spsr)), value, false);
    return OneReg(cpu, KvmSystemReg(reg), value, false);
}
int hv_vcpu_set_sys_reg(hv_vcpu_t cpu, hv_sys_reg_t reg, Types::U64 value)
{
    if (reg == HV_SYS_REG_ID_AA64PFR0_EL1)
    {
        Types::U64 native = 0;
        const int error = OneReg(cpu, KvmSystemReg(reg), &native, false);
        if (error) return error;
        if (native == value) return 0;
        if ((value & 15) == 2 && ((native ^ value) & ~Types::U64(15)) == 0)
        {
            // The shared interpreter implements AArch32 EL0. KVM restricts
            // ID register writes to native capabilities, so emulate the three
            // kernel feature probes with breakpoints, leaving the image intact.
            cpu->pfr0Override = value;
            cpu->emulatePfr0 = true;
            return 0;
        }
    }
    if ((reg & ~0x79u) == HV_SYS_REG_DBGBVR0_EL1)
    {
        const auto slot = (reg >> 3) & 15;
        if (reg & 1) cpu->debug.arch.dbg_bcr[slot] = value;
        else cpu->debug.arch.dbg_bvr[slot] = value;
        return ioctl(cpu->fd, KVM_SET_GUEST_DEBUG, &cpu->debug) < 0 ? errno : 0;
    }
    if (reg == HV_SYS_REG_MDSCR_EL1) return 0; // KVM owns the interceptor's debug state.
    if (reg == HV_SYS_REG_ELR_EL1) return OneReg(cpu, CoreReg(offsetof(kvm_regs, elr_el1)), &value, true);
    if (reg == HV_SYS_REG_SPSR_EL1) return OneReg(cpu, CoreReg(offsetof(kvm_regs, spsr)), &value, true);
    return OneReg(cpu, KvmSystemReg(reg), &value, true);
}
int hv_vcpu_get_simd_fp_reg(hv_vcpu_t cpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t* value)
{
    return reg < 32 ? OneReg(cpu, CoreReg(offsetof(kvm_regs, fp_regs.vregs) + reg * 16, KVM_REG_SIZE_U128), value, false) : EINVAL;
}
int hv_vcpu_set_simd_fp_reg(hv_vcpu_t cpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t value)
{
    return reg < 32 ? OneReg(cpu, CoreReg(offsetof(kvm_regs, fp_regs.vregs) + reg * 16, KVM_REG_SIZE_U128), &value, true) : EINVAL;
}
int hv_vcpu_set_trap_debug_exceptions(hv_vcpu_t cpu, bool enabled)
{
    cpu->debug.control = enabled ? KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_USE_HW : 0;
    return ioctl(cpu->fd, KVM_SET_GUEST_DEBUG, &cpu->debug) < 0 ? errno : 0;
}
// KVM_SET_GUEST_DEBUG uses a separate bank from the guest's debug registers,
// so guest accesses cannot overwrite the interceptor's breakpoint slots.
int hv_vcpu_set_trap_debug_reg_accesses(hv_vcpu_t, bool) { return 0; }

const char* Hvf::BackendName() { return "kvm"; }

static const char* HostRequirement(int fd, unsigned& slotCount)
{
    if (ioctl(fd, KVM_GET_API_VERSION, 0) != KVM_API_VERSION) return "incompatible KVM API version";
    if (sysconf(_SC_PAGESIZE) != 4096) return "KVM requires a 4 KiB host page size";
    const int slots = ioctl(fd, KVM_CHECK_EXTENSION, KVM_CAP_NR_MEMSLOTS);
    if (slots <= 0 || ioctl(fd, KVM_CHECK_EXTENSION, KVM_CAP_READONLY_MEM) <= 0)
        return "KVM requires read-only memory slots";
    if (ioctl(fd, KVM_CHECK_EXTENSION, KVM_CAP_ARM_NISV_TO_USER) <= 0)
        return "KVM requires userspace access to ARM memory aborts without a valid syndrome";
    if (ioctl(fd, KVM_CHECK_EXTENSION, KVM_CAP_COUNTER_OFFSET) <= 0)
        return "KVM requires the shared ARM counter offset API";
    slotCount = static_cast<unsigned>(slots);
    return nullptr;
}

static const char* VmRequirement(int fd)
{
    kvm_device_attr filter = {};
    filter.group = KVM_ARM_VM_SMCCC_CTRL;
    filter.attr = KVM_ARM_VM_SMCCC_FILTER;
    if (ioctl(fd, KVM_HAS_DEVICE_ATTR, &filter) < 0) return "KVM requires ARM SMCCC forwarding";

    kvm_create_device gic = {};
    gic.type = KVM_DEV_TYPE_ARM_VGIC_V3;
    gic.flags = KVM_CREATE_DEVICE_TEST;
    if (ioctl(fd, KVM_CREATE_DEVICE, &gic) < 0) return "KVM requires GICv3";
    return nullptr;
}

bool Hvf::Available()
{
    const int fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (fd < 0)
    {
        std::snprintf(errorText, sizeof(errorText), "KVM is unavailable: /dev/kvm: %s; use --backend interpreter", std::strerror(errno));
        return false;
    }
    unsigned slotCount = 0;
    const char* reason = HostRequirement(fd, slotCount);
    if (!reason)
    {
        const int probeVm = ioctl(fd, KVM_CREATE_VM, KVM_VM_TYPE_ARM_IPA_SIZE(IPA_BITS));
        if (probeVm < 0) reason = "KVM could not create a 36-bit VM";
        else
        {
            reason = VmRequirement(probeVm);
            close(probeVm);
        }
    }
    close(fd);
    if (reason) std::snprintf(errorText, sizeof(errorText), "%s; use --backend interpreter", reason);
    return reason == nullptr;
}
const char* Hvf::LastError() { return errorText; }
Types::U64 Hvf::RedistributorBase() { return REDISTRIBUTOR_BASE; }
Types::U64 Hvf::VirtualCounter() { return Counter() - counterOrigin; }

Types::Status Hvf::Initialise(Types::U32 count)
{
    failed.store(false); stopping.store(false); changingSlots.store(false); errorText[0] = 0;
    coreCount = count; kernelOffset = 0; returnsReady = false; kernelOffsetKnown = false; mappedEpss = false;
    featureReads.clear();
    exits = mmioExits = monitorExits = fastReturns = concurrentMmio = illegalReturns = asynchronousReturns = 0;
    if (count == 0 || count > Types::NUM_CORES || Machine::ActiveConfig().bootChain)
    { errno = ENOTSUP; Fail("KVM requires 1..8 cores and direct kernel boot"); return Types::Status::Unsupported; }
    kvmFd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (!Check(kvmFd, "open /dev/kvm")) return Types::Status::Unsupported;
    if (const char* reason = HostRequirement(kvmFd, maxSlots))
    { errno = ENOTSUP; Fail(reason); return Types::Status::Unsupported; }
    if (Machine::ActiveConfig().interpretArm32 &&
        ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_GUEST_DEBUG_HW_BPS) < 6)
    { errno = ENOTSUP; Fail("ARM32 interpretation requires six KVM hardware breakpoints"); return Types::Status::Unsupported; }
    vmFd = ioctl(kvmFd, KVM_CREATE_VM, KVM_VM_TYPE_ARM_IPA_SIZE(IPA_BITS));
    if (!Check(vmFd, "create 36-bit KVM VM")) return Types::Status::Unsupported;
    kvm_enable_cap noSyndrome = {};
    noSyndrome.cap = KVM_CAP_ARM_NISV_TO_USER;
    if (!Check(ioctl(vmFd, KVM_ENABLE_CAP, &noSyndrome), "enable KVM cache-maintenance exits")) return Types::Status::Unsupported;
    // Forward PSCI and vendor SMC/HVC calls, keeping KVM's reserved architectural calls.
    for (const Types::U32 base : {0x81000000u, 0xc1000000u})
    {
        kvm_smccc_filter filter = {};
        filter.base = base; filter.nr_functions = base == 0x81000000u ? 0x3f000000u : 0x3effffffu; filter.action = KVM_SMCCC_FILTER_FWD_TO_USER;
        if (!DeviceAttr(vmFd, KVM_ARM_VM_SMCCC_CTRL, KVM_ARM_VM_SMCCC_FILTER, &filter)) return Types::Status::Unsupported;
    }
    slots.clear();
    for (unsigned bank = 0; bank < Memory::BankCount(); ++bank)
    {
        Types::U64 base = 0, bytes = 0;
        Memory::BankAt(bank, base, bytes);
        slots.push_back({base, bytes, true, bank});
        if (!SetSlot(bank, slots.back())) return Types::Status::Fault;
    }
    std::sort(slots.begin(), slots.end(), [](const Slot& a, const Slot& b) { return a.base < b.base; });
    const int mappingBytes = ioctl(kvmFd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (mappingBytes < static_cast<int>(sizeof(kvm_run))) return Types::Status::Unsupported;
    runBytes = mappingBytes;
    for (unsigned i = 0; i < count; ++i)
    {
        auto& cpu = cores[i].cpu;
        cpu.fd = ioctl(vmFd, KVM_CREATE_VCPU, i);
        if (!Check(cpu.fd, "create KVM vCPU")) return Types::Status::Fault;
        kvm_vcpu_init init = {};
        if (!Check(ioctl(vmFd, KVM_ARM_PREFERRED_TARGET, &init), "query KVM CPU target")) return Types::Status::Fault;
        init.features[0] |= 1u << KVM_ARM_VCPU_PSCI_0_2;
        if (ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_ARM_PTRAUTH_ADDRESS) > 0 &&
            ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_ARM_PTRAUTH_GENERIC) > 0)
            init.features[0] |= (1u << KVM_ARM_VCPU_PTRAUTH_ADDRESS) | (1u << KVM_ARM_VCPU_PTRAUTH_GENERIC);
        if (!Check(ioctl(cpu.fd, KVM_ARM_VCPU_INIT, &init), "initialize KVM vCPU")) return Types::Status::Fault;
        Types::U64 mpidr = Types::U64(i) << 8;
        if (hv_vcpu_set_sys_reg(&cpu, KvmSys(3,0,0,0,5), mpidr))
        { errno = ENOTSUP; Fail("configure Samsung CPU affinities"); return Types::Status::Unsupported; }
        cpu.run = static_cast<kvm_run*>(mmap(nullptr, runBytes, PROT_READ | PROT_WRITE, MAP_SHARED, cpu.fd, 0));
        if (cpu.run == MAP_FAILED) { cpu.run = nullptr; Fail("map KVM vCPU state"); return Types::Status::Fault; }
        cores[i].started = false;
    }
    kvm_create_device device = {};
    device.type = KVM_DEV_TYPE_ARM_VGIC_V3;
    if (!Check(ioctl(vmFd, KVM_CREATE_DEVICE, &device), "create KVM GICv3")) return Types::Status::Unsupported;
    gicFd = device.fd;
    Types::U64 distributor = Gic::SM8550_GICD_BASE, redistributor = REDISTRIBUTOR_BASE;
    // Device-tree SPI numbers exclude the 32 SGI/PPI INTIDs. In particular,
    // the debug UARTs use SPI 870/871, which are INTIDs 902/903.
    Types::U32 interrupts = 928;
    if (!DeviceAttr(gicFd, KVM_DEV_ARM_VGIC_GRP_ADDR, KVM_VGIC_V3_ADDR_TYPE_DIST, &distributor) ||
        !DeviceAttr(gicFd, KVM_DEV_ARM_VGIC_GRP_ADDR, KVM_VGIC_V3_ADDR_TYPE_REDIST, &redistributor) ||
        !DeviceAttr(gicFd, KVM_DEV_ARM_VGIC_GRP_NR_IRQS, 0, &interrupts) ||
        !DeviceAttr(gicFd, KVM_DEV_ARM_VGIC_GRP_CTRL, KVM_DEV_ARM_VGIC_CTRL_INIT, nullptr)) return Types::Status::Unsupported;
    if (!Types::IsOk(Irq::SetSink(Interrupt, nullptr))) return Types::Status::Fault;
    Rkp::SetProtectionHandler(ProtectMemory);
    return Types::Status::Ok;
}
void Hvf::RequestStop() { stopping.store(true); }
void Hvf::Shutdown()
{
    RequestStop();
    for (auto& native : cores)
    {
        if (native.thread.joinable()) { pthread_kill(native.thread.native_handle(), KICK_SIGNAL); native.thread.join(); }
        if (native.cpu.run) munmap(native.cpu.run, runBytes);
        if (native.cpu.fd >= 0) close(native.cpu.fd);
        native.cpu = {};
    }
    if (gicFd >= 0) close(gicFd);
    if (vmFd >= 0) close(vmFd);
    if (kvmFd >= 0) close(kvmFd);
    gicFd = vmFd = kvmFd = -1;
    if (signalInstalled) sigaction(KICK_SIGNAL, &previousKick, nullptr);
    signalInstalled = false;
    slots.clear(); coreCount = 0;
    Clock::SetCounterSource(nullptr);
    Rkp::SetProtectionHandler(nullptr);
}
Machine::RunResult Hvf::Run(Types::U64 budget, Machine::SliceHook hook, void* context)
{
    Machine::RunResult result = {};
    if (budget || vmFd < 0)
    {
        result.status = Types::Status::Unsupported;
        result.stopReason = "KVM requires an initialized VM and --max 0; use --run-seconds to limit runtime";
        return result;
    }
    struct sigaction action = {};
    action.sa_handler = KickHandler;
    sigemptyset(&action.sa_mask);
    if (sigaction(KICK_SIGNAL, &action, &previousKick) < 0)
    { Fail("install KVM kick signal"); result.status = Types::Status::Fault; result.stopReason = errorText; return result; }
    signalInstalled = true;
    counterOrigin = Counter();
    kvm_arm_counter_offset counter = {};
    counter.counter_offset = counterOrigin;
    if (!Check(ioctl(vmFd, KVM_ARM_SET_COUNTER_OFFSET, &counter), "configure shared KVM counter offset"))
    { result.status = Types::Status::Unsupported; result.stopReason = errorText; return result; }
    Clock::SetCounterSource(VirtualCounter);
    if (!MapEpssPages())
    { result.status = Types::Status::Fault; result.stopReason = errorText; return result; }
    // Native vCPUs can update guest page tables while ARM32 code is being
    // interpreted; validate cached translations as on the macOS backend.
    Mmu::SetValidatedCaching(Machine::ActiveConfig().interpretArm32);
    Gpu::StartWorker(deviceMutex, nullptr);
    Mdss::StartEngine(deviceMutex);
    Ufs::StartWorker();
    Video::StartWorker(nullptr);
    {
        std::lock_guard<std::mutex> lock(deviceMutex);
        for (unsigned i = 0; i < coreCount && !failed.load(); ++i) cores[i].thread = std::thread(RunCore, i);
    }
    unsigned serviceTick = 0;
    while (!stopping.load())
    {
        RefreshEpssCounters();
        {
            std::lock_guard<std::mutex> lock(deviceMutex);
            Mdss::ServiceVsync(); Gpu::ServiceCompletions(); Video::Poll(); Camera::Poll();
            Wlan::Poll(); Qca6490::Poll(); UsbHost::Poll(); Glink::Service();
            if (hook && !hook(context, 0)) { result.hookStopped = true; RequestStop(); }
        }
        // Regular signals bound KVM_RUN, including a guest waiting in WFI.
        if ((++serviceTick % 128) == 0 || stopping.load())
            for (unsigned i = 0; i < coreCount; ++i)
                if (cores[i].thread.joinable()) pthread_kill(cores[i].thread.native_handle(), KICK_SIGNAL);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (unsigned i = 0; i < coreCount; ++i)
        if (cores[i].thread.joinable()) pthread_kill(cores[i].thread.native_handle(), KICK_SIGNAL);
    for (unsigned i = 0; i < coreCount; ++i) if (cores[i].thread.joinable()) cores[i].thread.join();
    Mmu::SetValidatedCaching(false);
    Ufs::StopWorker(); Video::StopWorker(); Mdss::StopEngine(); Gpu::StopWorker();
    result.status = failed.load() ? Types::Status::Fault : Types::Status::Ok;
    result.stopReason = failed.load() ? errorText : result.hookStopped ? "a slice hook requested a stop" : "native execution stopped";
    result.guestNanos = Clock::GuestNanos(); result.lastPc = Machine::CoreAt(0).pc;
    result.poweredCores = Machine::PoweredCoreCount();
    std::string stats;
    StatsLine(stats);
    LOG_INFO(Log::Category::Machine, "%s", stats.c_str());
    return result;
}
void Hvf::RegisterSnapshot() {} // Native KVM state has no snapshot format yet.
bool Hvf::RequestSnapshot(const char*) { return false; }
void Hvf::StatsLine(std::string& out)
{
    out += "kvm exits=" + std::to_string(exits.load()) + " mmio=" + std::to_string(mmioExits.load()) + " monitor=" + std::to_string(monitorExits.load()) + " fast_returns=" + std::to_string(fastReturns.load()) + " concurrent_mmio=" + std::to_string(concurrentMmio.load()) + " arm32_returns=" + std::to_string(illegalReturns.load()) + " arm32_async_returns=" + std::to_string(asynchronousReturns.load());
}

static Types::U32 ReadBe32(const Types::U8* bytes)
{
    return (Types::U32(bytes[0]) << 24) | (Types::U32(bytes[1]) << 16) | (Types::U32(bytes[2]) << 8) | bytes[3];
}

bool Hvf::PatchDeviceTree(void* bytes, Types::U64 length)
{
    if (length < 40) return false;
    auto* data = static_cast<Types::U8*>(bytes);
    Types::U64 offset = ReadBe32(data + 8);
    const Types::U64 strings = ReadBe32(data + 12);
    bool timer[64] = {};
    unsigned depth = 0;
    bool found = false;
    uint64_t frequency = 0;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    while (offset + 4 <= length)
    {
        const auto token = ReadBe32(data + offset);
        offset += 4;
        if (token == 1)
        {
            if (depth >= 64) return false;
            const auto* end = static_cast<const Types::U8*>(std::memchr(data + offset, 0, length - offset));
            if (!end) return false;
            timer[depth++] = std::strcmp(reinterpret_cast<char*>(data + offset), "timer") == 0;
            offset = (end - data + 4) & ~Types::U64(3);
        }
        else if (token == 2) { if (!depth) return false; --depth; }
        else if (token == 3)
        {
            if (!depth || offset + 8 > length) return false;
            const auto size = ReadBe32(data + offset);
            const Types::U64 name = strings + ReadBe32(data + offset + 4);
            offset += 8;
            if (offset + size > length || name >= length || !std::memchr(data + name, 0, length - name)) return false;
            if (timer[depth - 1] && size == 4 && std::strcmp(reinterpret_cast<char*>(data + name), "clock-frequency") == 0)
            {
                for (unsigned i = 0; i < 4; ++i) data[offset + i] = frequency >> ((3 - i) * 8);
                found = true;
                LOG_INFO(Log::Category::Machine, "kvm: architectural timer frequency %llu Hz", frequency);
            }
            offset = (offset + size + 3) & ~Types::U64(3);
        }
        else if (token == 9) return found;
        else if (token != 4) return false;
    }
    return false;
}
