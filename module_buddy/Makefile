# SPDX-License-Identifier: GPL-2.0
#
# Makefile for the linux ext4-filesystem routines.
#

obj-m += module_buddy.o

module_buddy-y	:= super.o

KDIR := /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

module_buddy-m	+= mm/page_alloc.o calc/calclock.o
module_buddy-m	+= mm/memory.o mm/swap.o mm/memcontrol.o perlru/init_lruvec.o
module_buddy-m	+= mm/pgtable-generic.o mm/pool.o mm/pool_lru.o mm/comp_pte.o
module_buddy-m	+= mm/comp_mapping.o mm/huge_memory.o

default:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
