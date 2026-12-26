#!/usr/bin/env python3
"""Host unit test for bkdm1_alignment.h against BiometricKit nodevis.c v3 stateful graph builder."""

import os
from pathlib import Path
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[2]
HDR_DIR = REPO / "userland/src/services"

C_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "bkdm1_alignment.h"
#include "bkdm1_private.h"

static uint16_t rd_u16(const uint8_t *b, size_t off) {
    return (uint16_t)b[off] | ((uint16_t)b[off + 1] << 8);
}

static int16_t rd_i16(const uint8_t *b, size_t off) {
    return (int16_t)rd_u16(b, off);
}

/* Stateful replica of BiometricKit sub_1CB0791D0 + sub_1CB07A8F8 (TouchID/nodevis.c). */
struct nodevis_vertex {
    int16_t idx;
    int16_t ext_id;
    int16_t root_id;
    int16_t comp_idx;
};

struct nodevis_comp {
    int16_t node_count;
    int16_t mapi_node_count;
};

struct nodevis_set {
    uint32_t num_vertices;
    uint32_t num_comps;
    struct nodevis_vertex vertices[300];
    struct nodevis_comp comps[300];
};

static void simulate_nodevis_step(struct nodevis_set *set, const uint8_t *pkt, bool expect_redundant) {
    assert(rd_u16(pkt, 0) == 3060u);
    assert(rd_u16(pkt, 2) == 3u);
    int16_t n = rd_i16(pkt, 4);
    int16_t new_idx = rd_i16(pkt, 6);
    int16_t rem_idx = rd_i16(pkt, 8);
    int16_t scale = rd_i16(pkt, 46);
    assert(n >= 0 && n < 300);
    assert(scale != 0);
    assert(rem_idx == -1);

    for (int16_t i = 0; i < n; i++) {
        size_t off = 48u + (size_t)i * 10u;
        int16_t x = rd_i16(pkt, off + 2);
        int16_t y = rd_i16(pkt, off + 4);
        int16_t root = rd_i16(pkt, off + 6);
        assert(x >= -400 && x <= 400);
        assert(y >= -400 && y <= 400);
        assert(root >= 0 && root < n);
    }

    if (new_idx != -1) {
        assert(new_idx >= 0 && new_idx < n);
        /* Verify no duplicate ext_id already exists in set->vertices. */
        for (uint32_t k = 0; k < set->num_vertices; k++) {
            assert(set->vertices[k].ext_id != new_idx);
        }
        size_t off = 48u + (size_t)new_idx * 10u;
        int16_t root = rd_i16(pkt, off + 6);
        struct nodevis_vertex *v = &set->vertices[set->num_vertices];
        v->idx = (int16_t)set->num_vertices;
        v->ext_id = new_idx;
        v->root_id = root;
        v->comp_idx = -1;
        set->num_vertices++;

        if (root != new_idx) {
            for (uint32_t k = 0; k + 1u < set->num_vertices; k++) {
                if (set->vertices[k].ext_id == root) {
                    v->comp_idx = set->vertices[k].comp_idx;
                    break;
                }
            }
            /* Reproduces the exact bug from fp-b4r1: comp_idx must never stay -1! */
            assert(v->comp_idx >= 0 && (uint32_t)v->comp_idx < set->num_comps);
        } else {
            v->comp_idx = (int16_t)set->num_comps;
            set->comps[set->num_comps].node_count = 0;
            set->comps[set->num_comps].mapi_node_count = 0;
            set->num_comps++;
        }
        set->comps[v->comp_idx].node_count++;
        set->comps[v->comp_idx].mapi_node_count++;
    }

    /* Exact sub_1CB07A8F8 histogram verification under ASan/UBSan. */
    uint16_t *hist = calloc(set->num_comps ? set->num_comps : 1u, sizeof(uint16_t));
    assert(hist != NULL);
    for (uint32_t k = 0; k < set->num_vertices; k++) {
        int16_t cidx = set->vertices[k].comp_idx;
        assert(cidx >= 0 && (uint32_t)cidx < set->num_comps);
        hist[cidx]++;
    }
    for (uint32_t c = 0; c < set->num_comps; c++) {
        assert(hist[c] == (uint16_t)set->comps[c].node_count);
    }
    free(hist);

    assert(rd_i16(pkt, 3048) == n);
    assert(rd_i16(pkt, 3050) >= 0);
    assert(rd_i16(pkt, 3052) == n);
    assert(rd_i16(pkt, 3054) >= 0);
    uint16_t flags = rd_u16(pkt, 3058);
    assert(((flags & 1u) != 0) == expect_redundant);
}

int main(void) {
    /* The lock screen can offer a match only after the first passcode unlock.
     * The device mask and the client lockout enum use different encodings:
     * 0x208 sets both bit 3 (unlock) and bit 9 (Apple Pay / payment). */
    const uint32_t ready = kAKSFlagBeenUnlocked | kAKSFlagLocked;
    assert(bkdm1_session_state(true, ready, 0, false, true) == 0x208u);
    assert(bkdm1_sks_lockout_state(true, ready, 0, false, true, false) == 0x008u);
    assert(bkdm1_sks_lockout_state(true, ready, 0, false, false, true) == 0x200u);
    assert(bkdm1_session_state(true, kAKSFlagLocked, 0, false, true) == 16u);
    assert(bkdm1_session_state(true, ready | kAKSFlagThreshold, 0, false, true) == 2u);
    assert(bkdm1_session_state(true, ready, 30, false, true) == 2u);
    assert(bkdm1_session_state(true, ready, 0, true, true) == 4u);
    assert(bkdm1_session_state(false, ready, 0, false, true) == 0u);
    assert(bkdm1_session_state(true, ready | kAKSFlagNoPin, 0, false, true) == 0u);
    assert(bkdm1_session_state(true, ready, 0, false, false) == 0u);

    struct nodevis_set set = { 0 };
    uint8_t pkt[BKDM1_ALIGNMENT_BYTES];

    bkdm1_build_alignment_packet(pkt, 0, false);
    simulate_nodevis_step(&set, pkt, false);
    assert(set.num_vertices == 0 && set.num_comps == 0);

    for (uint32_t step = 1; step <= BKDM1_ALIGNMENT_MAX_NODES; step++) {
        bkdm1_build_alignment_packet(pkt, step, false);
        simulate_nodevis_step(&set, pkt, false);
        assert(set.num_vertices == step && set.num_comps == 1u);

        /* Consuming new_node_idx makes any repeat pullAlignmentData read an idempotent no-op. */
        bkdm1_consume_alignment_new_node(pkt);
        assert(rd_i16(pkt, 6) == -1);
        simulate_nodevis_step(&set, pkt, false);
        assert(set.num_vertices == step && set.num_comps == 1u);
    }

    /* Verify BiometricSupport 0x229506c70 selectedIdentitiesBlob (4B count + 20B sep_ident[]). */
    uint8_t uuid_a[16] = { 0x7d, 0xd7, 0xe1, 0x50, 0xca, 0x5a, 0x44, 0xf4, 0x90, 0xec, 0x3c, 0xc3, 0x30, 0x1a, 0x11, 0x45 };
    uint8_t uuid_b[16] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00 };
    uint8_t blob[24] = { 0 };
    uint32_t cnt = 1u, uid501 = 501u;
    memcpy(blob + 0, &cnt, 4);
    memcpy(blob + 4, &uid501, 4);
    memcpy(blob + 8, uuid_a, 16);
    assert(bkdm1_selected_bytes_allow(NULL, 0, 501u, uuid_a));
    assert(bkdm1_selected_bytes_allow(blob, sizeof(blob), 501u, uuid_a));
    assert(!bkdm1_selected_bytes_allow(blob, sizeof(blob), 501u, uuid_b));
    assert(!bkdm1_selected_bytes_allow(blob, sizeof(blob), 502u, uuid_a));

    printf("test-bkdm1-align: all assertions passed\n");
    return 0;
}
"""


def main() -> None:
    with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as td:
        src = Path(td) / "harness.c"
        exe = Path(td) / "harness"
        src.write_text(C_HARNESS)
        subprocess.run(
            [
                "clang", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                f"-I{HDR_DIR}", str(src), "-o", str(exe),
            ],
            check=True,
        )
        out = subprocess.check_output([str(exe)], text=True)
        print(out.strip())


if __name__ == "__main__":
    main()
