ifdef KINDELIA_CHAIN_DIR
  CHAIN_DIR := $(KINDELIA_CHAIN_DIR)/clang
endif

ifndef CHAIN_DIR
  ifneq ($(wildcard ../kindelia-chain/clang/kindelia.c),)
    CHAIN_DIR := ../kindelia-chain/clang
  else ifneq ($(wildcard ./kindelia-chain/clang/kindelia.c),)
    CHAIN_DIR := ./kindelia-chain/clang
  else ifneq ($(wildcard ./vendor/kindelia-chain/clang/kindelia.c),)
    CHAIN_DIR := ./vendor/kindelia-chain/clang
  endif
endif

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
  CC ?= clang
else
  CC ?= gcc
endif

BUILD := build

.PHONY: all sim devnode kindelia test check-chain clean

all: sim devnode kindelia

check-chain:
	@test -f "$(CHAIN_DIR)/kindelia.c" || { \
		echo "ERROR: Could not locate kindelia-chain/clang/kindelia.c."; \
		echo "Clone kindelia-chain alongside this repo, or run: make CHAIN_DIR=/path/to/kindelia-chain/clang"; \
		exit 1; \
	}

$(BUILD):
	mkdir -p $(BUILD)

sim: $(BUILD)/kindelia-sim

$(BUILD)/kindelia-sim: sim/kindelia_sim.c | check-chain $(BUILD)
	$(CC) -O2 -I$(CHAIN_DIR) -pthread -o $@ sim/kindelia_sim.c

devnode: $(BUILD)/kindelia-devnode

$(BUILD)/kindelia-devnode: devnode/kindelia_devnode.c | check-chain $(BUILD)
	$(CC) -O2 -I$(CHAIN_DIR) -pthread -o $@ devnode/kindelia_devnode.c

kindelia: $(BUILD)/kindelia

$(BUILD)/kindelia: | check-chain $(BUILD)
	$(CC) -O2 -pthread -o $@ $(CHAIN_DIR)/kindelia.c

test: all
	node tests/test_devkit.mjs

clean:
	rm -rf $(BUILD)
