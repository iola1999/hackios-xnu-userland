#!/usr/bin/env python3
"""Host ASan+UBSan unit tests (C11 + C++17) for bkdm1_policy.h."""

from pathlib import Path
import subprocess
import tempfile

SERVICES = Path(__file__).resolve().parents[2] / "userland/src/services"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bkdm1_policy.h"

/*
 * Exact mirror of 23G90 BiometricKit:
 *   +[BKDevice lockoutState:fromDeviceLockoutState:error:]         (0x1cb05ddac)
 *   +[BKDevice extendedLockoutState:fromDeviceLockoutState:error:] (0x1cb082d38)
 */
static uint64_t bk_lockout_state(uint32_t w3)
{
    if (w3 & (1u << 6))  return 6u;
    if (w3 & (1u << 8))  return 7u;
    if (w3 & (1u << 4))  return 2u;
    if (w3 & (1u << 1))  return 3u;
    if (w3 & (1u << 2))  return 4u;
    if (w3 & (1u << 3))  return 1u;
    if (w3 & (1u << 11)) return 8u;
    return 5u;
}

static uint64_t bk_extended_lockout_state(uint32_t w3)
{
    uint64_t x8 = ((uint64_t)w3 >> 3) & 8u;
    uint64_t x9 = ((uint64_t)w3 >> 2) & 0x40u;
    x8 |= x9;
    x8 = (x8 & ~1ull) | (((uint64_t)w3 >> 4) & 1ull);
    x9 = ((uint64_t)w3 & 6u) | x8;
    x8 = x9;
    if (!(w3 & (1u << 3))) {
        x8 = x9 | 0x10u;
        if (w3 & (1u << 11)) {
            x8 = x9 | 0x90u;
        }
    }
    if (!(w3 & (1u << 9))) {
        x8 |= 0x20u;
    }
    return x8;
}

/*
 * Exact mirror of 23G90 LACBiometryHelper::_biolockoutStateForUser:request:error:
 * (0x1b238aa6c..0x1b238aa94).
 */
static uint64_t lac_filtered_extended_state(uint64_t ext, bool purpose_unlock, bool purpose_apple_pay)
{
    if (!purpose_unlock) {
        ext &= ~0x90ull;
    }
    if (!purpose_apple_pay) {
        ext &= ~0x20ull;
    }
    return ext;
}

static void make_uuid(uint8_t out[16], uint8_t tag)
{
    memset(out, 0, 16u);
    out[0] = 0xAAu;
    out[15] = tag;
}

static void test_sks_lockout_state(void)
{
    const uint32_t ready = kBKPolicyAKSFlagBeenUnlocked;

    /* Healthy default (unlock=1, apple_pay=1): 0x208 -> lockout=1, extended=0 for ALL purposes. */
    uint32_t healthy = bkdm1_sks_lockout_state(true, ready, 0, false, true, true);
    assert(healthy == kBKSKSStateHealthyDefault);
    assert(healthy == 0x208u);
    assert(!bkdm1_sks_is_locked_out(healthy));
    assert(bk_lockout_state(healthy) == 1u);
    assert(bk_extended_lockout_state(healthy) == 0u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(healthy), true, false) == 0u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(healthy), false, false) == 0u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(healthy), false, true) == 0u);

    /* Regression check: pre-fix 0x008 triggers extended 0x20 (Apple Pay disabled) when isPurposeApplePay=true. */
    uint32_t no_pay = bkdm1_sks_lockout_state(true, ready, 0, false, true, false);
    assert(no_pay == 0x008u);
    assert(bk_lockout_state(no_pay) == 1u);
    assert(bk_extended_lockout_state(no_pay) == 0x20u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(no_pay), true, false) == 0u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(no_pay), false, false) == 0u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(no_pay), false, true) == 0x20u);

    /* Unlock disabled, Apple Pay enabled: 0x200 blocks unlock (0x10) while allowing apps & Apple Pay (0). */
    uint32_t pay_only = bkdm1_sks_lockout_state(true, ready, 0, false, false, true);
    assert(pay_only == 0x200u);
    assert(bk_extended_lockout_state(pay_only) == 0x10u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(pay_only), true, false) == 0x10u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(pay_only), false, false) == 0u);
    assert(lac_filtered_extended_state(bk_extended_lockout_state(pay_only), false, true) == 0u);

    /* Both disabled -> 0x000. */
    uint32_t both_off = bkdm1_sks_lockout_state(true, ready, 0, false, false, false);
    assert(both_off == 0u);
    assert(bk_lockout_state(both_off) == 5u);
    assert(bk_extended_lockout_state(both_off) == 0x30u);

    /* Before first unlock -> 0x010 (lockout=2, extended bit 0 set). */
    uint32_t bfu = bkdm1_sks_lockout_state(true, kBKPolicyAKSFlagLocked, 0, false, true, true);
    assert(bfu == kBKSKSStateBeforeFirstUnlock);
    assert(!bkdm1_sks_is_locked_out(bfu));
    assert(bk_lockout_state(bfu) == 2u);
    assert((bk_extended_lockout_state(bfu) & 0x01u) != 0u);

    /* 5-fail bio lockout -> 0x004 (lockout=4, extended bit 2 set). */
    uint32_t bio_lo = bkdm1_sks_lockout_state(true, ready, 0, true, true, true);
    assert(bio_lo == kBKSKSStateBioLockout);
    assert(bkdm1_sks_is_locked_out(bio_lo));
    assert(bk_lockout_state(bio_lo) == 4u);
    assert((bk_extended_lockout_state(bio_lo) & 0x04u) != 0u);

    /* Passcode backoff / AKS threshold -> 0x002 (lockout=3, extended bit 1 set). */
    uint32_t pc_lo1 = bkdm1_sks_lockout_state(true, ready | kBKPolicyAKSFlagThreshold, 0, false, true, true);
    uint32_t pc_lo2 = bkdm1_sks_lockout_state(true, ready, 30, false, true, true);
    assert(pc_lo1 == kBKSKSStatePasscodeLockout);
    assert(pc_lo2 == kBKSKSStatePasscodeLockout);
    assert(bkdm1_sks_is_locked_out(pc_lo1));
    assert(bk_lockout_state(pc_lo1) == 3u);
    assert((bk_extended_lockout_state(pc_lo1) & 0x02u) != 0u);

    /* Combined passcode + bio lockout -> 0x006 (lockout=3 wins per BKDevice priority, both extended bits set). */
    uint32_t both_lo = bkdm1_sks_lockout_state(true, ready, 60, true, true, true);
    assert(both_lo == (kBKSKSStatePasscodeLockout | kBKSKSStateBioLockout));
    assert(bkdm1_sks_is_locked_out(both_lo));
    assert(bk_lockout_state(both_lo) == 3u);
    assert((bk_extended_lockout_state(both_lo) & 0x06u) == 0x06u);

    /* Unqueried or no-pin -> 0x000. */
    assert(bkdm1_sks_lockout_state(false, ready, 0, false, true, true) == 0u);
    assert(bkdm1_sks_lockout_state(true, ready | kBKPolicyAKSFlagNoPin, 0, false, true, true) == 0u);
}

static void test_enroll_rollback_authorization(void)
{
    uint8_t u1[16], u2[16], u3[16], zero[16];
    make_uuid(u1, 1);
    make_uuid(u2, 2);
    make_uuid(u3, 3);
    memset(zero, 0, sizeof(zero));

    struct bkdm1_policy_ident local[5];
    struct bkdm1_policy_ident driver[5];
    memset(local, 0, sizeof(local));
    memset(driver, 0, sizeof(driver));

    /* Case 1: 1st-finger commit cancelled/failed -> local={}, driver={u1} -> AUTHORIZED. */
    driver[0].uid = 501u;
    memcpy(driver[0].uuid, u1, 16u);
    assert(bkdm1_enroll_rollback_authorized(501u, u1, NULL, 0u, driver, 1u));

    /* Case 2: 2nd-finger commit cancelled/failed -> local={u1}, driver={u1, u2} -> AUTHORIZED. */
    local[0].uid = 501u;
    memcpy(local[0].uuid, u1, 16u);
    driver[1].uid = 501u;
    memcpy(driver[1].uuid, u2, 16u);
    assert(bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, driver, 2u));

    /* Order independence: driver={u2, u1}, local={u1} -> AUTHORIZED. */
    memcpy(driver[0].uuid, u2, 16u);
    memcpy(driver[1].uuid, u1, 16u);
    assert(bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, driver, 2u));

    /* Case 3: Fresh UUID already published into local catalog (EEXIST) -> REFUSED. */
    local[1].uid = 501u;
    memcpy(local[1].uuid, u2, 16u);
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 2u, driver, 2u));

    /* Case 4: Pre-existing mismatch in other identity -> local={u3}, driver={u1, u2} -> REFUSED. */
    memcpy(local[0].uuid, u3, 16u);
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, driver, 2u));

    /* Case 5: Driver has duplicate fresh UUID -> driver={u2, u2}, local={u1} -> REFUSED. */
    memcpy(local[0].uuid, u1, 16u);
    memcpy(driver[0].uuid, u2, 16u);
    memcpy(driver[1].uuid, u2, 16u);
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, driver, 2u));

    /* Case 6: Wrong UID in driver or local -> REFUSED. */
    memcpy(driver[0].uuid, u1, 16u);
    memcpy(driver[1].uuid, u2, 16u);
    driver[0].uid = 0u;
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, driver, 2u));
    driver[0].uid = 501u;
    local[0].uid = 0u;
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, driver, 2u));
    local[0].uid = 501u;

    /* Case 7: Extra count mismatch (driver=3, local=1) or zero/NULL fresh_uuid -> REFUSED. */
    driver[2].uid = 501u;
    memcpy(driver[2].uuid, u3, 16u);
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, driver, 3u));
    assert(!bkdm1_enroll_rollback_authorized(501u, zero, local, 1u, driver, 2u));
    assert(!bkdm1_enroll_rollback_authorized(501u, NULL, local, 1u, driver, 2u));
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 1u, NULL, 2u));
    assert(!bkdm1_enroll_rollback_authorized(501u, u2, local, 5u, driver, 6u));

    /* Case 8: 5th-finger commit (max capacity) -> local=4, driver=5 -> AUTHORIZED. */
    uint8_t u4[16], u5[16];
    make_uuid(u4, 4);
    make_uuid(u5, 5);
    uint8_t *all[5] = { u1, u2, u3, u4, u5 };
    for (size_t i = 0; i < 4u; i++) {
        local[i].uid = 501u;
        memcpy(local[i].uuid, all[i], 16u);
    }
    for (size_t i = 0; i < 5u; i++) {
        driver[i].uid = 501u;
        memcpy(driver[i].uuid, all[i], 16u);
    }
    assert(bkdm1_enroll_rollback_authorized(501u, u5, local, 4u, driver, 5u));

    /* Case 9: Duplicate entries in local catalog -> REFUSED. */
    memcpy(local[3].uuid, u1, 16u);
    assert(!bkdm1_enroll_rollback_authorized(501u, u5, local, 4u, driver, 5u));
}

static void test_catalog_flags_and_uuid_sync(void)
{
    /* Clearing template list drops Loaded (0x2) so checkCatacombForUser: (state & 3 == 1) retries reload. */
    uint32_t flags = kBKPolicyCatalogLoaded;
    flags = bkdm1_catalog_flags_on_clear(flags);
    assert(flags == 0u);
    assert(((kBKPolicyCatalogPresent | flags) & 3u) == 1u);

    /* Dirty bit (0x4) survives clear so unsaved removals are never silently overwritten. */
    flags = kBKPolicyCatalogLoaded | kBKPolicyCatalogDirty;
    flags = bkdm1_catalog_flags_on_clear(flags);
    assert(flags == kBKPolicyCatalogDirty);
    assert((flags & kBKPolicyCatalogLoaded) == 0u);

    /* Catacomb UUID (pbioc) persistence sync check. */
    uint8_t ua[16], ub[16], zero[16];
    make_uuid(ua, 0x11);
    make_uuid(ub, 0x22);
    memset(zero, 0, sizeof(zero));

    assert(bkdm1_catacomb_uuid_needs_persist(false, zero, ua));
    assert(bkdm1_catacomb_uuid_needs_persist(false, NULL, ua));
    assert(bkdm1_catacomb_uuid_needs_persist(true, ub, ua));
    assert(!bkdm1_catacomb_uuid_needs_persist(true, ua, ua));
    assert(!bkdm1_catacomb_uuid_needs_persist(false, zero, zero));
    assert(!bkdm1_catacomb_uuid_needs_persist(true, ua, NULL));
}

int main(void)
{
    test_sks_lockout_state();
    test_enroll_rollback_authorization();
    test_catalog_flags_and_uuid_sync();
    printf("bkdm1_policy: all SKS lockout, rollback, catalog clear, and pbioc sync tests passed\n");
    return 0;
}
'''

if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as td:
        for ext, compiler, std in [
            ("c", "clang", "-std=c11"),
            ("cpp", "clang++", "-std=c++17"),
        ]:
            src = Path(td) / f"policy.{ext}"
            exe = Path(td) / f"policy-{ext}"
            src.write_text(HARNESS)
            subprocess.run(
                [
                    "xcrun", "--sdk", "macosx", compiler, std,
                    "-Wall", "-Wextra", "-Werror", "-pedantic",
                    "-fsanitize=address,undefined",
                    "-I", str(SERVICES),
                    str(src), "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=15)
