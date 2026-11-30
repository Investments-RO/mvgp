.DEFAULT_GOAL := all

BUILD_DIR = build
CC = gcc
NVCC = nvcc
ARCH_FLAGS = -march=native
CUDA_INCLUDE = $(shell dirname "$$(dirname "$$(readlink -f "$$(command -v "$(NVCC)")")")")/include

ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
NATIVE := $(ROOT)/native
SOURCE_REVISION := source-archive
ifneq ($(wildcard $(ROOT)/../.git),)
SOURCE_REVISION := $(shell git -C "$(ROOT)/.." rev-parse --verify HEAD)
endif
DEFINES := -DMVGP -DMVGP_EMBEDDED_FINAL -DMVGP_FINAL_BUILD '-DMVGP_SOURCE_REVISION="$(SOURCE_REVISION)"'
COMPILE_FLAGS := -std=c11 -O3 $(ARCH_FLAGS) -ffp-contract=off -flto -pthread
LIBRARIES := -lm -ljson-c -lcrypto -lz -ldl -lrt

WORKER_SOURCES := mgen2.c mgen2-cpu.c mgen2-discovery.c mgen2-evaluate.c mgen2-genome.c \
    mgen-market-native.c mgen-hints.c mvgp-gpu.c mvgp-learning.c mvgp-prediction.c \
    executor.c mgen-execution-archive.c mgen2-transport.c mgen-rule-counters.c \
    mgen-gp-final.c mgen-final-client.c mgen-verdict-cache.c engine.c plan.c \
    market-cache.c lab-monte-carlo.c mgen-cache-stream.c lz4.c xxhash.c \
    mvgp-boost.c xgboost-c-api.c mvgp-worker-config.c
WORKER_OBJECTS := $(addprefix $(BUILD_DIR)/,$(WORKER_SOURCES:.c=.o))
SYNC_OBJECTS := $(addprefix $(BUILD_DIR)/,mvgp-fetch.o mvgp-worker-config.o)
FETCH_OBJECTS := $(BUILD_DIR)/mgen-rpc-fetch.o $(SYNC_OBJECTS)
SUPERVISOR_OBJECTS := $(BUILD_DIR)/mvgp-supervisor.o $(SYNC_OBJECTS)

.PHONY: all cuda
all: $(BUILD_DIR)/mvgp $(BUILD_DIR)/mvgp-fetch $(BUILD_DIR)/mvgp-supervisor

$(BUILD_DIR):
	mkdir -p "$@"

$(BUILD_DIR)/%.o: $(NATIVE)/%.c | $(BUILD_DIR)
	$(CC) $(DEFINES) $(COMPILE_FLAGS) -MMD -MP -c "$<" -o "$@"

$(BUILD_DIR)/mvgp: $(WORKER_OBJECTS)
	$(CC) $(COMPILE_FLAGS) $^ $(LIBRARIES) -Wl,-rpath,'$$ORIGIN' -o "$@"

$(BUILD_DIR)/mvgp-fetch: $(FETCH_OBJECTS)
	$(CC) $(COMPILE_FLAGS) $^ -ljson-c -lcrypto -o "$@"

$(BUILD_DIR)/mvgp-supervisor: $(SUPERVISOR_OBJECTS)
	$(CC) $(COMPILE_FLAGS) $^ -ljson-c -lcrypto -o "$@"

cuda: $(BUILD_DIR)/mvgp-cuda.so

$(BUILD_DIR)/average.ptx: $(NATIVE)/mvgp-cuda.cu $(NATIVE)/mvgp-mc.cu | $(BUILD_DIR)
	$(NVCC) -O3 -arch=compute_75 --fmad=false --ftz=false --prec-div=true --ptx "$<" -o "$@"

$(BUILD_DIR)/ptx-embed: $(NATIVE)/mvgp-ptx-embed.c | $(BUILD_DIR)
	$(CC) -std=c11 -O2 "$<" -o "$@"

$(BUILD_DIR)/average.c: $(BUILD_DIR)/average.ptx $(BUILD_DIR)/ptx-embed
	"$(BUILD_DIR)/ptx-embed" "$<" "$@"

$(BUILD_DIR)/mvgp-cuda.so: $(NATIVE)/mvgp-cuda-driver.c $(BUILD_DIR)/average.c
	$(CC) -std=c11 -O3 -fPIC -shared -pthread -I"$(CUDA_INCLUDE)" $^ -ldl -o "$@"

-include $(sort $(WORKER_OBJECTS:.o=.d) $(FETCH_OBJECTS:.o=.d) $(SUPERVISOR_OBJECTS:.o=.d))
