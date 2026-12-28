#pragma once

#define SCHEDULER_RESCHEDULE_VECTOR 0xe1
// Ring-zero software entry only. Never route an APIC interrupt here.
#define SCHEDULER_YIELD_VECTOR 0xe2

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
int apic_reserve_message_irq(LevelIrqHandler handler, void *context, uint32_t *address, uint16_t *data);
// Release a message vector after device setup fails with interrupts masked.
void apic_release_unused_message_irq(int irq);
bool apic_device_irq_active(int irq);
// Acknowledge the device interrupt and report whether to reconsider scheduling.
bool apic_handle_device_irq(uint64_t slot);
void lapic_send_reschedule(uint32_t apic_id);
#endif
