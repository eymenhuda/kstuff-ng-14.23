#include "fpkg_msgbuf_backend.h"
#include "fpkg_msgbuf_layout.h"
#include "fpkg_msgbuf_profile.h"
#include "a53_transport.h"
#include "fpkg_bootstrap_common.h"
#include <ps5/klog.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "utils.h"

extern uint64_t sceKernelReadTsc(void);
extern const uint8_t fpkg_alias_blob_common_start[];
extern const uint8_t fpkg_alias_blob_common_end[];

_Static_assert(FPKG_BOOTSTRAP_RECORD_COUNT == FPKG_MSGBUF_RECORD_COUNT,
               "MSGBUF worker record count");
_Static_assert(sizeof(struct fpkg_bootstrap_record) == 16,
               "MSGBUF record ABI");

_Static_assert(MSGBUF_NEW_TABLE_PUBLISH_SIZE == 0x18U &&
               MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX >=
                   MSGBUF_DECI_PREFIX_SIZE + 0x20U &&
               MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX + 0x18U + 0x117U <
                   MSGBUF_NEW_TABLE_SNAPSHOT_SIZE &&
               MSGBUF_NEW_TABLE_PUBLISH_OFF_1200 -
                   MSGBUF_NEW_TABLE_SNAPSHOT_PREFIX +
                   MSGBUF_NEW_TABLE_SNAPSHOT_SIZE <=
                   MSGBUF_NEW_TABLE_READ_LANDING_OFF &&
               MSGBUF_NEW_TABLE_READ_LANDING_OFF < 0x2000U,
               "11.60+ table publication suffix bounds");
_Static_assert(MSGBUF_NEW_WORKER_VA_1160 + MSGBUF_NEW_MAX_LANDING_SPAN <=
                   0x123000U &&
               MSGBUF_NEW_WORKER_VA_1200 + MSGBUF_NEW_MAX_LANDING_SPAN <=
                   0x124000U,
               "11.60+ GET_MSGBUF worker must fit dev text page tail");
_Static_assert(MSGBUF_NEW_WORKER_VA_1160 - MSGBUF_DECI_PREFIX_SIZE >=
                   0x1225a0U &&
               MSGBUF_NEW_WORKER_VA_1200 - MSGBUF_DECI_PREFIX_SIZE >=
                   0x1235a0U,
               "GET_MSGBUF response must start after the dev text image");
_Static_assert(MSGBUF_NEW_WORKER_VA_12_13_DEVKIT -
                   MSGBUF_DECI_PREFIX_SIZE >= 0x12459dU + 0x80U &&
               MSGBUF_NEW_WORKER_VA_12_13_DEVKIT +
                   MSGBUF_WORKER_UPLOAD_SIZE + 0x8cU <= 0x125000U,
               "12.x/13.x devkit worker and DMA spill must fit mapped text tail");
_Static_assert(MSGBUF_WORKER_UPLOAD_SIZE <= MSGBUF_NEW_MAX_LANDING_SPAN &&
               MSGBUF_NEW_WORKER_VA_1160 +
                   MSGBUF_WORKER_UPLOAD_SIZE <= 0x123000U &&
               MSGBUF_NEW_WORKER_VA_1200 +
                   MSGBUF_WORKER_UPLOAD_SIZE <= 0x124000U,
               "GET_MSGBUF worker and table publication bounds");

/* Alias-L2 bootstrap (14.00-14.42): the old WRITE_MEMORY / MP4 far-write
 * apertures are gone. The worker is uploaded into the DMA buffer and executed
 * through a race-rewritten L2 alias + GET_MMU dispatch gate. The worker
 * restores the full dispatch window from the plan snapshot. */
#define ALIAS_1423_L2_TABLE_VA   0x102000ULL
#define ALIAS_1423_L1_ENTRY_VA   0x100008ULL
#define ALIAS_1423_DISPATCH_VA   0x11F1D0ULL
#define ALIAS_1423_DISPATCH_LEN  0x290U
#define ALIAS_1423_UXN_BIT       0x0040000000000000ULL
#define ALIAS_1423_TEST_DESC     0x78000751ULL
#define ALIAS_1423_EXEC_DESC     0x780007D1ULL
#define ALIAS_1423_STOCK_TEST    0x79000741ULL
#define ALIAS_1423_STOCK_EXEC    0x79200741ULL
#define ALIAS_1423_TEST_VA       0x79000C00ULL
#define ALIAS_1423_EXEC_VA       0x79200C00ULL
#define ALIAS_1423_LANDING       0x19E000ULL
#define ALIAS_1423_BLOB_OFF      0xC00U
#define ALIAS_1423_BLOB_SIZE     0x3B8U
#define ALIAS_1423_CONFIG_OFF    0x380U
#define ALIAS_1423_RESP_OFF      0x4000U
#define ALIAS_1423_T_TEST        0x88002E30ULL
#define ALIAS_1423_T_EXEC        0x88002E38ULL
/* L2[0x1CC] (VA 0x79800000) aliases PA 0x88000000 with AttrIdx4 Normal WB.
 * Writing the dispatch gate through this cacheable alias keeps the A53
 * data cache coherent with the low dispatch VA, even after a warm restart. */
#define ALIAS_1423_L2_DISP_IDX   0x1CCU
#define ALIAS_1423_L2_DISP_DESC  0x88000751ULL
#define ALIAS_1423_T_L2_DISP     0x88002E50ULL
#define ALIAS_1423_T_GATE        0x7981F2A0ULL

static int alias_1423_read_u64(uint64_t va, uint64_t *out) {
    return a53_transport_alias_read_1423(va, ALIAS_1423_LANDING,
                                         out, sizeof(*out));
}

static int alias_l2_firmware_supported(uint32_t firmware) {
    return firmware == 0x14000000U || firmware == 0x14100000U ||
           firmware == 0x14200000U || firmware == 0x14220000U ||
           firmware == 0x14230000U || firmware == 0x14400000U ||
           firmware == 0x14420000U;
}

/* GET_MMU dispatch handler (type 0x01200021): 14.00/14.10 a53.elf keeps the
 * 0x111864 entry, while 14.20+ moved it to 0x111908. */
static uint64_t alias_l2_get_mmu_handler_va(uint32_t firmware) {
    return (firmware == 0x14000000U || firmware == 0x14100000U)
        ? 0x111864ULL : 0x111908ULL;
}

static int alias_install_1423(const struct fpkg_msgbuf_address_profile *profile,
                              const struct fpkg_bootstrap_record *records,
                              uint32_t count) {
    extern uint64_t sceKernelReadTsc(void);
    enum { REQUEST_SIZE = 0x7A8U, PLAN_SIZE = 0x740U,
           RESTORE_OFF = 0x10U + FPKG_BOOTSTRAP_COUNT * 16U,
           RESPONSE_RESULT_OFF = 0x58U };
    _Static_assert(sizeof(struct fpkg_bootstrap_deci_plan) == RESTORE_OFF,
                   "alias plan header/records layout");
    _Static_assert(RESTORE_OFF + ALIAS_1423_DISPATCH_LEN == PLAN_SIZE,
                   "alias plan snapshot layout");
    _Static_assert(REQUEST_SIZE == 0x68U + PLAN_SIZE,
                   "alias request layout");
    if (!profile || !records || count != FPKG_BOOTSTRAP_RECORD_COUNT ||
        !alias_l2_firmware_supported(profile->firmware)) {
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 invalid backend arguments\n");
        return FPKG_PATCH_FAILURE;
    }
    if ((uintptr_t)fpkg_alias_blob_common_end -
            (uintptr_t)fpkg_alias_blob_common_start != ALIAS_1423_BLOB_SIZE) {
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 worker blob size mismatch\n");
        return FPKG_PATCH_FAILURE;
    }
    const struct fpkg_bootstrap_address_range ranges[] = {
        {0x04e00000ULL, 0x04f00000ULL},
        {0x06400000ULL, 0x06500000ULL},
    };
    uint32_t invalid_index = 0;
    if (!fpkg_bootstrap_validate_records(records, count, ranges,
            sizeof(ranges) / sizeof(ranges[0]), &invalid_index)) {
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 record %u has unexpected VA 0x%lx\n",
                    invalid_index, (unsigned long)records[invalid_index].address);
        return FPKG_PATCH_FAILURE;
    }
    uint64_t l1 = 0, buf_desc = 0, test_desc = 0, exec_desc = 0;
    /* L1[1], the L2 entries we touch and the GET_MMU dispatch snapshot all
     * live in the same contiguous dev-text window: read them in ONE A53
     * roundtrip instead of three (~2.7 s saved). */
    enum {
        PRE_READ_BASE = (int)ALIAS_1423_L1_ENTRY_VA,
        PRE_READ_END  = (int)(ALIAS_1423_DISPATCH_VA + ALIAS_1423_DISPATCH_LEN),
        PRE_READ_LEN  = PRE_READ_END - PRE_READ_BASE,
    };
    uint8_t* pre = (uint8_t*)malloc(PRE_READ_LEN);
    if (!pre ||
        a53_transport_alias_read_1423((uint64_t)PRE_READ_BASE,
                                      (uint64_t)PRE_READ_END, pre,
                                      PRE_READ_LEN) != 0) {
        free(pre);
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 initial pre-read failed\n");
        return FPKG_PATCH_FAILURE;
    }
    memcpy(&l1, pre, sizeof(l1));
    memcpy(&buf_desc, pre + (ALIAS_1423_L2_TABLE_VA + 0x1C0U * 8U - (uint64_t)PRE_READ_BASE), sizeof(buf_desc));
    memcpy(&test_desc, pre + (ALIAS_1423_L2_TABLE_VA + 0x1C8U * 8U - (uint64_t)PRE_READ_BASE), sizeof(test_desc));
    memcpy(&exec_desc, pre + (ALIAS_1423_L2_TABLE_VA + 0x1C9U * 8U - (uint64_t)PRE_READ_BASE), sizeof(exec_desc));
    uint8_t snapshot[ALIAS_1423_DISPATCH_LEN];
    memcpy(snapshot, pre + (ALIAS_1423_DISPATCH_VA - (uint64_t)PRE_READ_BASE), sizeof(snapshot));
    free(pre);
    if ((l1 & 3ULL) != 3ULL ||
        (l1 & 0x0000FFFFFFFFF000ULL) != 0x88002000ULL) {
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 L1[1] mismatch: 0x%llx\n",
                    (unsigned long long)l1);
        return FPKG_PATCH_FAILURE;
    }
    if ((buf_desc & ~ALIAS_1423_UXN_BIT) != 0x78000741ULL ||
        (test_desc & ~ALIAS_1423_UXN_BIT) != ALIAS_1423_STOCK_TEST ||
        (exec_desc & ~ALIAS_1423_UXN_BIT) != ALIAS_1423_STOCK_EXEC) {
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 L2 table is not stock: "
                    "buf=0x%llx test=0x%llx exec=0x%llx\n",
                    (unsigned long long)buf_desc,
                    (unsigned long long)test_desc,
                    (unsigned long long)exec_desc);
        return FPKG_PATCH_FAILURE;
    }
    {
        uint64_t type = 0, size = 0, handler = 0;
        const size_t bb = 0x11F258U - (size_t)ALIAS_1423_DISPATCH_VA;
        const size_t mm = 0x11F298U - (size_t)ALIAS_1423_DISPATCH_VA;
        memcpy(&type, snapshot + bb + 8, 8);
        memcpy(&size, snapshot + bb + 0x10, 8);
        memcpy(&handler, snapshot + bb + 0x18, 8);
        if (type != 0x01050030ULL || size != 0x28ULL ||
            handler != profile->handler_va) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 GET_BACKTRACE stock mismatch: handler=0x%llx expected=0x%llx\n",
                        (unsigned long long)handler,
                        (unsigned long long)profile->handler_va);
            return FPKG_PATCH_FAILURE;
        }
        memcpy(&type, snapshot + mm + 8, 8);
        memcpy(&size, snapshot + mm + 0x10, 8);
        memcpy(&handler, snapshot + mm + 0x18, 8);
        const uint64_t expected_mmu = alias_l2_get_mmu_handler_va(profile->firmware);
        if (type != 0x01200021ULL || size != 0x30ULL ||
            handler != expected_mmu) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 GET_MMU stock mismatch: handler=0x%llx expected=0x%llx\n",
                        (unsigned long long)handler,
                        (unsigned long long)expected_mmu);
            return FPKG_PATCH_FAILURE;
        }
    }
    uint8_t blob[ALIAS_1423_BLOB_SIZE];
    uint8_t verify[ALIAS_1423_BLOB_SIZE];
    memcpy(blob, fpkg_alias_blob_common_start, sizeof(blob));
    {
        struct fpkg_bootstrap_worker_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.request_bytes = PLAN_SIZE;
        cfg.restore_words = ALIAS_1423_DISPATCH_LEN / 8U;
        cfg.response_va = profile->response_va;
        cfg.restore_va = ALIAS_1423_DISPATCH_VA;
        memcpy(blob + ALIAS_1423_CONFIG_OFF, &cfg, sizeof(cfg));
    }
    if (a53_transport_alias_dma_write_1423(ALIAS_1423_BLOB_OFF, blob,
                                           sizeof(blob)) != 0 ||
        a53_transport_alias_dma_read_1423(ALIAS_1423_BLOB_OFF, verify,
                                          sizeof(verify)) != 0 ||
        memcmp(verify, blob, sizeof(blob)) != 0) {
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 DMA worker upload failed\n");
        return FPKG_PATCH_FAILURE;
    }

    /* From here on A53 page tables are mutated: any failure needs a reboot. */
    klog_printf("kstuff-ng: fpkg: alias-1423 race writable test L2[0x1C8] -> 0x%llx\n",
                (unsigned long long)ALIAS_1423_TEST_DESC);
    {
        int ok = 0;
        for (unsigned attempt = 1; attempt <= 3 && !ok; attempt++) {
            if (a53_transport_alias_race_1423(ALIAS_1423_T_TEST,
                                              (uint32_t)ALIAS_1423_TEST_DESC) != 0) {
                klog_printf("kstuff-ng: fpkg: [!] alias-1423 test race failed\n");
                return FPKG_PATCH_REBOOT_REQUIRED;
            }
            if (alias_1423_read_u64(ALIAS_1423_L2_TABLE_VA + 0x1C8U * 8U,
                                    &test_desc) != 0)
                break;
            if (test_desc == ALIAS_1423_TEST_DESC)
                ok = 1;
            else
                klog_printf("kstuff-ng: fpkg: alias-1423 test race retry %u readback 0x%llx\n",
                            attempt, (unsigned long long)test_desc);
        }
        if (!ok) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 test PTE readback 0x%llx\n",
                        (unsigned long long)test_desc);
            return FPKG_PATCH_REBOOT_REQUIRED;
        }
    }
    if (a53_transport_alias_read_1423(ALIAS_1423_TEST_VA,
                                      ALIAS_1423_TEST_VA + 0x1000ULL,
                                      verify, sizeof(verify)) != 0 ||
        memcmp(verify, blob, sizeof(blob)) != 0) {
        klog_printf("kstuff-ng: fpkg: [!] alias-1423 writable alias readback mismatch\n");
        return FPKG_PATCH_REBOOT_REQUIRED;
    }
    klog_printf("kstuff-ng: fpkg: alias-1423 writable alias verified, race R-X L2[0x1C9]\n");
    {
        /* L2[0x1C9] (exec) and L2[0x1CC] (dispatch alias) are two entries in
         * the same 0x28-byte window: race both, then verify both in ONE A53
         * readback instead of two (~1.5 s saved). */
        uint64_t disp_desc = 0;
        int exec_ok = 0, disp_ok = 0;
        for (unsigned attempt = 1; attempt <= 3 && !(exec_ok && disp_ok); attempt++) {
            if (!exec_ok &&
                a53_transport_alias_race_1423(ALIAS_1423_T_EXEC,
                                              (uint32_t)ALIAS_1423_EXEC_DESC) != 0) {
                klog_printf("kstuff-ng: fpkg: [!] alias-1423 exec alias race failed\n");
                return FPKG_PATCH_REBOOT_REQUIRED;
            }
            if (!disp_ok &&
                a53_transport_alias_race_1423(ALIAS_1423_T_L2_DISP,
                                              (uint32_t)ALIAS_1423_L2_DISP_DESC) != 0) {
                klog_printf("kstuff-ng: fpkg: [!] alias-1423 dispatch alias race failed\n");
                return FPKG_PATCH_REBOOT_REQUIRED;
            }
            uint64_t l2[0x28U / sizeof(uint64_t)] = {0};
            if (a53_transport_alias_read_1423(ALIAS_1423_L2_TABLE_VA + 0x1C8U * 8U,
                                              ALIAS_1423_L2_TABLE_VA + 0x1C8U * 8U
                                                  + sizeof(l2),
                                              l2, sizeof(l2)) != 0)
                break;
            exec_desc = l2[0x08U / 8U];
            disp_desc = l2[0x20U / 8U];
            exec_ok = exec_desc == ALIAS_1423_EXEC_DESC;
            disp_ok = disp_desc == ALIAS_1423_L2_DISP_DESC;
            if (!exec_ok)
                klog_printf("kstuff-ng: fpkg: alias-1423 exec race retry %u readback 0x%llx\n",
                            attempt, (unsigned long long)exec_desc);
            if (!disp_ok)
                klog_printf("kstuff-ng: fpkg: alias-1423 dispatch alias race retry %u readback 0x%llx\n",
                            attempt, (unsigned long long)disp_desc);
        }
        if (!exec_ok) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 exec alias race/readback failed: 0x%llx\n",
                        (unsigned long long)exec_desc);
            return FPKG_PATCH_REBOOT_REQUIRED;
        }
        if (!disp_ok) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 dispatch alias PTE readback 0x%llx\n",
                        (unsigned long long)disp_desc);
            return FPKG_PATCH_REBOOT_REQUIRED;
        }
    }
    {
        uint32_t gate[6] = {0};
        int ok = 0;
        for (unsigned attempt = 1; attempt <= 3 && !ok; attempt++) {
            if (a53_transport_alias_race_1423(ALIAS_1423_T_GATE,
                                              (uint32_t)ALIAS_1423_EXEC_VA) != 0) {
                klog_printf("kstuff-ng: fpkg: [!] alias-1423 dispatch gate race failed\n");
                return FPKG_PATCH_REBOOT_REQUIRED;
            }
            /* The gate write goes through the cacheable 0x79800000 alias, so
             * the low-VA readback and the A53 dispatcher see the new entry
             * without the old 1.5 MB cache-eviction read (~2.9 s). */
            memset(gate, 0, sizeof(gate));
            if (a53_transport_alias_read_1423(0x11F2A0ULL, ALIAS_1423_LANDING,
                                              gate, sizeof(gate)) != 0)
                break;
            if (gate[0] == 0x28U && gate[1] == 0x28U &&
                gate[2] == 0x02050030U && gate[3] == 0U &&
                gate[4] == (uint32_t)ALIAS_1423_EXEC_VA && gate[5] == 0U) {
                ok = 1;
                break;
            }
            klog_printf("kstuff-ng: fpkg: alias-1423 gate race retry %u readback: "
                        "%x %x %x %x %x %x\n", attempt,
                        gate[0], gate[1], gate[2], gate[3], gate[4], gate[5]);
            if (!(gate[0] == 0x01200021U && gate[1] == 0U &&
                  gate[2] == 0x30U && gate[3] == 0U &&
                  gate[4] == (uint32_t)alias_l2_get_mmu_handler_va(profile->firmware) &&
                  gate[5] == 0U))
                break;
        }
        if (!ok) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 gate readback mismatch: "
                        "%x %x %x %x %x %x\n",
                        gate[0], gate[1], gate[2], gate[3], gate[4], gate[5]);
            return FPKG_PATCH_REBOOT_REQUIRED;
        }
    }
    {
        uint64_t nonce = sceKernelReadTsc() ^
                         ((uint64_t)profile->firmware << 24) ^
                         0x1423A5A55A5A1423ULL;
        struct fpkg_bootstrap_worker_result reply;
        klog_printf("kstuff-ng: fpkg: alias-1423 invoke worker via %x/%x\n",
                    (unsigned)ALIAS_1423_EXEC_VA, 0x28U);
        if (a53_transport_alias_invoke_worker_1423(
                records, count, snapshot, sizeof(snapshot), nonce,
                &reply) != 0) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 worker invocation failed\n");
            return FPKG_PATCH_REBOOT_REQUIRED;
        }
        klog_printf("kstuff-ng: fpkg: alias-1423 worker nonce=%llx marker=0x%08x "
                    "status=%u index=%u verified=%u publications=%u\n",
                    (unsigned long long)reply.nonce, reply.marker,
                    reply.status, reply.index, reply.verified,
                    reply.publications);
        if (reply.nonce != nonce || reply.marker != 0xC0DE0001U ||
            reply.status != 0U || reply.index != FPKG_BOOTSTRAP_COUNT ||
            reply.verified != FPKG_BOOTSTRAP_COUNT ||
            reply.publications != 4U) {
            klog_printf("kstuff-ng: fpkg: [!] alias-1423 worker result invalid\n");
            return FPKG_PATCH_REBOOT_REQUIRED;
        }
        return FPKG_PATCH_SUCCESS;
    }
}

static int msgbuf_install(void *context,
                           const struct fpkg_bootstrap_record *records,
                           uint32_t count) {
    const struct fpkg_msgbuf_address_profile *profile = context;
    if (!profile || !records ||
        count != FPKG_BOOTSTRAP_RECORD_COUNT)
        return -1;
    return alias_install_1423(profile, records, count);
}

int fpkg_msgbuf_enable(struct fpkg_patch_transport *transport,
                       uint32_t firmware, enum fpkg_target_type target) {
    if (!transport ||
        (target != FPKG_TARGET_RETAIL && target != FPKG_TARGET_TESTKIT &&
         target != FPKG_TARGET_DEVKIT))
        return -1;
    const struct fpkg_msgbuf_address_profile *profile =
        fpkg_msgbuf_address_profile_for(firmware, target);
    if (!profile)
        return -1;
    transport->context = (void *)profile;
    transport->install_bootstrap = msgbuf_install;
    transport->bootstrap_write_backend = 0;
    return 0;
}
