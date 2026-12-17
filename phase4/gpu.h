#pragma once
#include <stdint.h>
void ps4_gpu_prepare(uint64_t vram_mb);
void ps4_gpu_dump(void);
void ps4_ioapic_probe(void);
void ps4_timer_probe(void);
