#pragma once

// Register adapter for the shared ARM32 return interceptor. These names match
// the small Hypervisor.framework register API used by Arm32Hvf.cpp.
#include "Types.hpp"
#include <linux/kvm.h>

struct KvmVcpu
{
    int fd = -1;
    kvm_run* run = nullptr;
    kvm_guest_debug debug = {};
    Types::U64 pfr0Override = 0;
    bool emulatePfr0 = false;
    bool returnsFiltered = false;
    bool illegalReturnReady = false;
    bool vectorStepping = false;
    unsigned applicationSlot = 0, vectorSlot = 0;
    unsigned compatFeatureSlot = ~0u;
    Types::U64 applicationReturn = 0, illegalVector = 0, returnFrameBytes = 0;
    Types::U64 featureAddresses[3] = {};
};
using hv_vcpu_t = KvmVcpu*;
using hv_return_t = int;
using hv_reg_t = unsigned;
using hv_sys_reg_t = unsigned;
using hv_simd_fp_reg_t = unsigned;
struct hv_simd_fp_uchar16_t { unsigned char bytes[16]; };
static constexpr int HV_SUCCESS = 0;
static constexpr unsigned HV_REG_X0 = 0, HV_REG_X22 = 22, HV_REG_X23 = 23;
static constexpr unsigned HV_REG_PC = 32, HV_REG_CPSR = 33, HV_REG_FPCR = 34, HV_REG_FPSR = 35;
static constexpr unsigned HV_SIMD_FP_REG_Q0 = 0;
constexpr unsigned KvmSys(unsigned op0, unsigned op1, unsigned crn, unsigned crm, unsigned op2)
{
    return (op0 << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2;
}
static constexpr unsigned HV_SYS_REG_ID_AA64PFR0_EL1 = KvmSys(3,0,0,4,0);
static constexpr unsigned HV_SYS_REG_SCTLR_EL1 = KvmSys(3,0,1,0,0);
static constexpr unsigned HV_SYS_REG_CPACR_EL1 = KvmSys(3,0,1,0,2);
static constexpr unsigned HV_SYS_REG_TTBR0_EL1 = KvmSys(3,0,2,0,0);
static constexpr unsigned HV_SYS_REG_TTBR1_EL1 = KvmSys(3,0,2,0,1);
static constexpr unsigned HV_SYS_REG_TCR_EL1 = KvmSys(3,0,2,0,2);
static constexpr unsigned HV_SYS_REG_MAIR_EL1 = KvmSys(3,0,10,2,0);
static constexpr unsigned HV_SYS_REG_CONTEXTIDR_EL1 = KvmSys(3,0,13,0,1);
static constexpr unsigned HV_SYS_REG_TPIDRRO_EL0 = KvmSys(3,3,13,0,3);
static constexpr unsigned HV_SYS_REG_ELR_EL1 = KvmSys(3,0,4,0,1);
static constexpr unsigned HV_SYS_REG_SPSR_EL1 = KvmSys(3,0,4,0,0);
static constexpr unsigned HV_SYS_REG_ESR_EL1 = KvmSys(3,0,5,2,0);
static constexpr unsigned HV_SYS_REG_FAR_EL1 = KvmSys(3,0,6,0,0);
static constexpr unsigned HV_SYS_REG_VBAR_EL1 = KvmSys(3,0,12,0,0);
static constexpr unsigned HV_SYS_REG_MDSCR_EL1 = KvmSys(2,0,0,2,2);
static constexpr unsigned HV_SYS_REG_DBGBVR0_EL1 = KvmSys(2,0,0,0,4);
static constexpr unsigned HV_SYS_REG_DBGBCR0_EL1 = KvmSys(2,0,0,0,5);
static constexpr unsigned HV_SYS_REG_DBGBVR4_EL1 = HV_SYS_REG_DBGBVR0_EL1 + 32;
static constexpr unsigned HV_SYS_REG_DBGBCR4_EL1 = HV_SYS_REG_DBGBCR0_EL1 + 32;
int hv_vcpu_get_reg(hv_vcpu_t cpu, hv_reg_t reg, Types::U64* value);
int hv_vcpu_set_reg(hv_vcpu_t cpu, hv_reg_t reg, Types::U64 value);
int hv_vcpu_get_sys_reg(hv_vcpu_t cpu, hv_sys_reg_t reg, Types::U64* value);
int hv_vcpu_set_sys_reg(hv_vcpu_t cpu, hv_sys_reg_t reg, Types::U64 value);
int hv_vcpu_get_simd_fp_reg(hv_vcpu_t cpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t* value);
int hv_vcpu_set_simd_fp_reg(hv_vcpu_t cpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t value);
int hv_vcpu_set_trap_debug_exceptions(hv_vcpu_t cpu, bool enabled);
int hv_vcpu_set_trap_debug_reg_accesses(hv_vcpu_t cpu, bool enabled);
