CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter -pthread
LDFLAGS ?= -lssl -lcrypto -lpthread

BUILD := build

COMMON_SRC := common/frame.c common/tls.c common/iobuf.c common/mux.c
COMMON_OBJ := $(COMMON_SRC:%.c=$(BUILD)/%.o)

SERVER_SRC := server/main.c
SERVER_OBJ := $(SERVER_SRC:%.c=$(BUILD)/%.o)

AGENT_SRC := agent/main.c
AGENT_OBJ := $(AGENT_SRC:%.c=$(BUILD)/%.o)

.PHONY: all clean certs test-local

all: $(BUILD)/tunneld $(BUILD)/agentd

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/tunneld: $(SERVER_OBJ) $(COMMON_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(BUILD)/agentd: $(AGENT_OBJ) $(COMMON_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

certs:
	@./tools/gen-certs.sh

clean:
	rm -rf $(BUILD)

# Local end-to-end test: launches tunneld + agentd in background, then
# pipes a request through the SOCKS5 endpoint.
test-local: all
	@./tools/test-local.sh
