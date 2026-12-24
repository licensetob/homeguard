LIB_NAME := libsns_sc403j

SDK_INC ?= ../../../../openhisilicon/include
CFLAGS += -O2 -Wall -fPIC -I$(SDK_INC)

SRCS := sc403j_cmos.c sc403j_sensor_ctl.c
OBJS := $(SRCS:.c=.o)

all: $(LIB_NAME).so

$(LIB_NAME).so: $(OBJS)
	$(CC) -shared -o $@ $(OBJS)

%.o: %.c sc403j_cmos_ex.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(LIB_NAME).so
