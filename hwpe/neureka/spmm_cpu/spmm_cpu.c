/*
 * CPU-only CSR SpMM benchmark for PULP cluster.
 *
 * The cluster cores compute C = A(CSR) * B(dense) without accessing the
 * SpMM HWPE. Inputs and output are placed in cluster L1/TCDM. Rows are
 * statically distributed across all active cluster cores.
 *
 * Execution time is measured with the cluster hardware timer exposed by
 * pulp-runtime's bench/bench.h (included through pulp.h in this runtime).
 * The timer is shared by the cluster and is controlled only by core 0.
 *
 * This test reuses the exact generated stimuli and golden output from
 * ../spmm/inc, so CPU and HWPE runs can be compared on identical data.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <pulp.h>
#include <bench/bench.h>

#include "../spmm/inc/tensor_dim.h"
#include "../spmm/inc/row_ptr_input.h"
#include "../spmm/inc/col_id_input.h"
#include "../spmm/inc/a_input.h"
#include "../spmm/inc/b_input.h"
#include "../spmm/inc/golden.h"
#include "../spmm/utils/spmm_utils.h"

#ifndef SPMM_CPU_REPEATS
#define SPMM_CPU_REPEATS 5
#endif

#define SPMM_L1_ALIGNMENT       32u
#define SPMM_MAX_CLUSTER_CORES  32u
#define SPMM_TIMER_PROBE_LOOPS  10000u

#if (SPMM_M != SPMM_K) || (SPMM_M != SPMM_N)
#error "This CPU benchmark currently expects square M=K=N matrices"
#endif
#if ((SPMM_M != 16u) && (SPMM_M != 32u) && (SPMM_M != 64u))
#error "Supported matrix sizes are 16, 32, and 64"
#endif
#if (SPMM_OUT_BITS != 8)
#error "This benchmark expects signed INT8 output"
#endif
#if (SPMM_CPU_REPEATS < 1)
#error "SPMM_CPU_REPEATS must be >= 1"
#endif

/* Shared pointers are initialized by core 0 and published through a barrier. */
static uint16_t *g_row_ptr_l1;
static uint8_t  *g_col_id_l1;
static int8_t   *g_a_l1;
static int8_t   *g_b_l1;
static volatile int8_t *g_c_l1;
static volatile int g_setup_status;
static volatile int g_compare_errors;
static volatile int g_timer_ok;
static volatile uint32_t g_timer_probe_ticks;
static volatile uint32_t g_cpu_elapsed_cycles;

/*
 * bench/bench.h exposes a cluster timer when ARCHI_HAS_FC is not defined,
 * which is the configuration used by this cluster-only regression.
 * Keep the FC alternative so the source remains buildable on both variants.
 */
static inline void spmm_timer_reset(unsigned int cluster_id)
{
#if defined(ARCHI_HAS_FC)
    (void)cluster_id;
    reset_timer();
#else
    reset_timer((int)cluster_id);
#endif
}

static inline void spmm_timer_start(unsigned int cluster_id)
{
#if defined(ARCHI_HAS_FC)
    (void)cluster_id;
    start_timer();
#else
    start_timer((int)cluster_id);
#endif
}

static inline void spmm_timer_stop(unsigned int cluster_id)
{
#if defined(ARCHI_HAS_FC)
    (void)cluster_id;
    stop_timer();
#else
    stop_timer((int)cluster_id);
#endif
}

static inline uint32_t spmm_timer_read(unsigned int cluster_id)
{
#if defined(ARCHI_HAS_FC)
    (void)cluster_id;
    return (uint32_t)get_time();
#else
    return (uint32_t)get_time((int)cluster_id);
#endif
}

static void *spmm_l1_alloc_aligned(size_t bytes)
{
    void *raw;
    uintptr_t aligned;

    raw = pi_l1_malloc(0, (int)(bytes + SPMM_L1_ALIGNMENT - 1u));
    if (raw == NULL)
        return NULL;

    aligned = ((uintptr_t)raw + (SPMM_L1_ALIGNMENT - 1u)) &
              ~((uintptr_t)SPMM_L1_ALIGNMENT - 1u);
    return (void *)aligned;
}

static inline int8_t spmm_wrap_int8(int32_t value)
{
    uint32_t low = ((uint32_t)value) & 0xFFu;
    int32_t signed_value = (low < 0x80u) ? (int32_t)low : ((int32_t)low - 256);
    return (int8_t)signed_value;
}

/* Each core computes a disjoint, contiguous subset of output rows. */
static void spmm_cpu_rows(
    const uint16_t *row_ptr,
    const uint8_t *col_id,
    const int8_t *a,
    const int8_t *b,
    volatile int8_t *c,
    unsigned int row_begin,
    unsigned int row_end)
{
    unsigned int row;

    for (row = row_begin; row < row_end; ++row) {
        int32_t acc[SPMM_N];
        unsigned int p;
        unsigned int col;

        for (col = 0; col < SPMM_N; ++col)
            acc[col] = 0;

        for (p = row_ptr[row]; p < row_ptr[row + 1u]; ++p) {
            const unsigned int k = (unsigned int)col_id[p];
            const int32_t a_value = (int32_t)a[p];
            const int8_t *b_row = &b[k * SPMM_N];

            for (col = 0; col < SPMM_N; ++col)
                acc[col] += a_value * (int32_t)b_row[col];
        }

        for (col = 0; col < SPMM_N; ++col)
            c[row * SPMM_N + col] = spmm_wrap_int8(acc[col]);
    }
}

static int spmm_prepare_l1(void)
{
    const size_t row_ptr_bytes = (size_t)SPMM_ROW_PTR_WORDS * SPMM_STREAM_WORD_BYTES;
    const size_t nnz_padded_bytes = (size_t)SPMM_NNZ_WORDS * SPMM_STREAM_WORD_BYTES;
    const size_t b_bytes = (size_t)SPMM_B_WORDS * SPMM_STREAM_WORD_BYTES;
    const size_t c_bytes = (size_t)SPMM_M * SPMM_N * sizeof(int8_t);

    g_row_ptr_l1 = (uint16_t *)spmm_l1_alloc_aligned(row_ptr_bytes);
    g_col_id_l1 = (uint8_t *)spmm_l1_alloc_aligned(nnz_padded_bytes);
    g_a_l1 = (int8_t *)spmm_l1_alloc_aligned(nnz_padded_bytes);
    g_b_l1 = (int8_t *)spmm_l1_alloc_aligned(b_bytes);
    g_c_l1 = (volatile int8_t *)spmm_l1_alloc_aligned(c_bytes);

    if ((g_row_ptr_l1 == NULL) || (g_col_id_l1 == NULL) ||
        (g_a_l1 == NULL) || (g_b_l1 == NULL) || (g_c_l1 == NULL)) {
        printf("[SPMM-CPU] ERROR: insufficient L1 memory for %ux%u benchmark\n",
               (unsigned)SPMM_M, (unsigned)SPMM_N);
        return 1;
    }

    /* Copy the same generated input arrays used by the HWPE regression. */
    memcpy(g_row_ptr_l1, row_ptr_inp, row_ptr_bytes);
    memcpy(g_col_id_l1, col_id_inp, nnz_padded_bytes);
    memcpy(g_a_l1, a_inp, nnz_padded_bytes);
    memcpy(g_b_l1, b_inp, b_bytes);
    memset((void *)g_c_l1, 0, c_bytes);

    if (spmm_check_csr(g_row_ptr_l1, g_col_id_l1) != 0) {
        printf("[SPMM-CPU] ERROR: generated CSR input is invalid\n");
        return 1;
    }

    return 0;
}

int main(void)
{
    const unsigned int core_id = (unsigned int)get_core_id();
    const unsigned int num_cores = (unsigned int)get_core_num();
    const unsigned int cluster_id = (unsigned int)rt_cluster_id();
    unsigned int row_begin;
    unsigned int row_end;
    unsigned int repeat;
    const uint32_t macs_per_iteration = (uint32_t)TOTAL_NNZ * (uint32_t)SPMM_N;
    uint32_t probe_i;
    volatile uint32_t probe_sink = 0u;
    uint32_t total_macs;
    uint32_t throughput_x100;

    if (cluster_id != 0u)
        return bench_cluster_forward(0);

    if ((num_cores == 0u) || (num_cores > SPMM_MAX_CLUSTER_CORES)) {
        if (core_id == 0u)
            printf("[SPMM-CPU] ERROR: unsupported cluster core count %u\n", num_cores);
        return 1;
    }

    if (core_id == 0u) {
        g_setup_status = spmm_prepare_l1();
        g_compare_errors = 0;
        g_timer_ok = 0;
        g_timer_probe_ticks = 0u;
        g_cpu_elapsed_cycles = 0u;
    }
    synch_barrier();

    if (g_setup_status != 0) {
        synch_barrier();
        return 1;
    }

    /* Even contiguous partitioning; supports M not divisible by core count. */
    row_begin = (SPMM_M * core_id) / num_cores;
    row_end = (SPMM_M * (core_id + 1u)) / num_cores;

    if (core_id == 0u) {
        printf("[SPMM-CPU] CPU-only CSR SpMM M=%u K=%u N=%u NNZ=%u\n",
               (unsigned)SPMM_M, (unsigned)SPMM_K, (unsigned)SPMM_N,
               (unsigned)TOTAL_NNZ);
        printf("[SPMM-CPU] Cluster cores=%u; rows statically partitioned; repeats=%u\n",
               num_cores, (unsigned)SPMM_CPU_REPEATS);
        printf("[SPMM-CPU] Inputs copied to L1 before timing; HWPE is not used\n");
        printf("[SPMM-CPU] Logical MACs per iteration=%u; repetitions=%u\n",
               (unsigned)macs_per_iteration,
               (unsigned)SPMM_CPU_REPEATS);
    }

    /* Check that the cluster timer advances before trusting its measurement. */
    if (core_id == 0u) {
        spmm_timer_stop(cluster_id);
        spmm_timer_reset(cluster_id);
        spmm_timer_start(cluster_id);

        for (probe_i = 0u; probe_i < SPMM_TIMER_PROBE_LOOPS; ++probe_i)
            probe_sink += probe_i;

        spmm_timer_stop(cluster_id);
        g_timer_probe_ticks = spmm_timer_read(cluster_id);
        g_timer_ok = (g_timer_probe_ticks != 0u);

        printf("[SPMM-CPU] Cluster timer self-test: %u ticks (%s)\n",
               (unsigned)g_timer_probe_ticks,
               g_timer_ok ? "PASS" : "FAIL");
        (void)probe_sink;
    }
    synch_barrier();

    /* One untimed warm-up reduces first-use instruction/data effects. */
    spmm_cpu_rows(g_row_ptr_l1, g_col_id_l1, g_a_l1, g_b_l1,
                  g_c_l1, row_begin, row_end);
    synch_barrier();

    /*
     * Core 0 controls the shared cluster timer. The start barrier releases all
     * worker cores only after the timer has started. The end barrier waits for
     * the slowest core before core 0 stops and reads the timer.
     * Synchronization overhead is included in the elapsed interval.
     */
    synch_barrier();
    if ((core_id == 0u) && (g_timer_ok != 0)) {
        spmm_timer_stop(cluster_id);
        spmm_timer_reset(cluster_id);
        spmm_timer_start(cluster_id);
    }
    synch_barrier();

    for (repeat = 0u; repeat < SPMM_CPU_REPEATS; ++repeat) {
        spmm_cpu_rows(g_row_ptr_l1, g_col_id_l1, g_a_l1, g_b_l1,
                      g_c_l1, row_begin, row_end);
    }

    synch_barrier();
    if ((core_id == 0u) && (g_timer_ok != 0)) {
        spmm_timer_stop(cluster_id);
        g_cpu_elapsed_cycles = spmm_timer_read(cluster_id);
    }
    synch_barrier();

    /* Numerical validation is kept separate from performance measurement. */
    if (core_id == 0u) {
        g_compare_errors = spmm_compare(
            (const volatile spmm_output_t *)g_c_l1,
            golden,
            (unsigned int)(SPMM_M * SPMM_N));

        if (g_compare_errors == 0)
            printf("[OK] SPMM-CPU %ux%u SUCCESS: 0 mismatch(es)\n",
                   (unsigned)SPMM_M, (unsigned)SPMM_N);
        else
            printf("[KO] SPMM-CPU %ux%u FAIL: %d mismatch(es)\n",
                   (unsigned)SPMM_M, (unsigned)SPMM_N, (int)g_compare_errors);

        if ((g_timer_ok != 0) && (g_cpu_elapsed_cycles != 0u)) {
            total_macs = macs_per_iteration * (uint32_t)SPMM_CPU_REPEATS;
            throughput_x100 =
                (total_macs * 100u + g_cpu_elapsed_cycles / 2u) /
                g_cpu_elapsed_cycles;

            printf("[SPMM-CPU] Elapsed cluster timer ticks=%u\n",
                   (unsigned)g_cpu_elapsed_cycles);
            printf("[SPMM-CPU] Total logical MACs=%u\n",
                   (unsigned)total_macs);
            printf("[SPMM-CPU] Throughput=%u.%02u MAC/cycle (8-core cluster)\n",
                   (unsigned)(throughput_x100 / 100u),
                   (unsigned)(throughput_x100 % 100u));
        } else {
            printf("[SPMM-CPU] ERROR: cluster timer did not return a valid count; "
                   "throughput unavailable.\n");
        }
    }

    synch_barrier();
    return (g_compare_errors != 0);
}
