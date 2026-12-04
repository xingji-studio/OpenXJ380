#pragma once

#define SCHEDULER_RESCHEDULE_VECTOR 0xe1

#ifndef __ASSEMBLER__
#include <stdint.h>

enum class LevelIrqResult
{
    Unclaimed,
    Handled,
    Reschedule,
};

// Permanent routes acknowledge their device with local IRQs masked.
using LevelIrqHandler = LevelIrqResult (*)(void *context);
int ioapic_register_level_irq(uint32_t gsi, bool active_low, LevelIrqHandler handler, void *context);
bool ioapic_level_irq_active(int irq);
// Acknowledge the level interrupt and report whether to reconsider scheduling.
bool ioapic_handle_level_irq(uint64_t slot);
void lapic_send_reschedule(uint32_t apic_id);
#endif
