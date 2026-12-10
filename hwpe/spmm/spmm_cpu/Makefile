# CPU-only CSR SpMM benchmark, using the same generated stimuli as ../spmm.
PULP_APP = test
PULP_APP_SRCS = spmm_cpu.c
PULP_CFLAGS += -O3

REPEATS ?= 1
PULP_CFLAGS += -DSPMM_CPU_REPEATS=$(REPEATS)

# Keep the same polling/runtime build conventions as the existing SpMM app.
ifeq ($(use_dma),1)
  PULP_CFLAGS += -DUSE_DMA
endif

ifneq ($(filter-out golden check-golden,$(MAKECMDGOALS)),)
  include $(PULP_SDK_HOME)/install/rules/pulp_rt.mk
else ifeq ($(MAKECMDGOALS),)
  include $(PULP_SDK_HOME)/install/rules/pulp_rt.mk
endif

PYTHON ?= python3
M ?= 32
K ?= 32
N ?= 32
SPARSITY ?= 0.60
SEED ?= 42
OUT_BITS ?= 8
EMPTY_ROW ?= -1
SPMM_DIR = ../spmm
GOLDEN_SCRIPT = $(SPMM_DIR)/spmm-golden-model/golden_model_spmm.py

.PHONY: golden check-golden all

golden:
	$(PYTHON) $(GOLDEN_SCRIPT) --rows $(M) --cols $(K) --b-cols $(N) --sparsity $(SPARSITY) --seed $(SEED) --out-bits $(OUT_BITS) --empty-row $(EMPTY_ROW) --output-dir $(SPMM_DIR)/inc

check-golden:
	$(PYTHON) $(GOLDEN_SCRIPT) --self-test

all: golden

# Ensure generated dimension/input headers exist before compiling the CPU kernel.
spmm_cpu.c: golden
