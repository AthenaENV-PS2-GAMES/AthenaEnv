ifndef ATHENA_SDK
$(error Set ATHENA_SDK to the extracted AthenaEnv native SDK)
endif

include $(ATHENA_SDK)/athena.mk
include $(PS2SDK)/samples/Makefile.pref

EE_BIN = improvements.elf
EE_OBJS = native.o
EE_INCS += $(ATHENA_INCS)
EE_LIBS = $(ATHENA_LIBS)
EE_LDFLAGS += $(ATHENA_LDFLAGS)
EE_CFLAGS += -std=gnu11 -O2 -Wall -Wextra

all: $(EE_BIN)

include $(PS2SDK)/samples/Makefile.eeglobal
