/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/common/elf_types.h>

STATIC int check_segment_memory(My_Elf_Phdr *phdr, ulong prev_end);
