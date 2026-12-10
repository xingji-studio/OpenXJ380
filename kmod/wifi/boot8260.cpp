// SPDX-License-Identifier: ISC AND BSD-3-Clause
/*	$OpenBSD: if_iwm.c,v 1.419 2025/12/01 16:30:46 stsp Exp $	*/

/*
 * Copyright (c) 2014, 2016 genua gmbh <info@genua.de>
 *   Author: Stefan Sperling <stsp@openbsd.org>
 * Copyright (c) 2014 Fixup Software Ltd.
 * Copyright (c) 2017 Stefan Sperling <stsp@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*-
 * Based on BSD-licensed source modules in the Linux iwlwifi driver,
 * which were used as the reference documentation for this implementation.
 *
 ***********************************************************************
 *
 * This file is provided under a dual BSD/GPLv2 license.  When using or
 * redistributing this file, you may do so under either license.
 *
 * GPL LICENSE SUMMARY
 *
 * Copyright(c) 2007 - 2013 Intel Corporation. All rights reserved.
 * Copyright(c) 2013 - 2015 Intel Mobile Communications GmbH
 * Copyright(c) 2016 Intel Deutschland GmbH
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110,
 * USA
 *
 * The full GNU General Public License is included in this distribution
 * in the file called COPYING.
 *
 * Contact Information:
 *  Intel Linux Wireless <ilw@linux.intel.com>
 * Intel Corporation, 5200 N.E. Elam Young Parkway, Hillsboro, OR 97124-6497
 *
 *
 * BSD LICENSE
 *
 * Copyright(c) 2005 - 2013 Intel Corporation. All rights reserved.
 * Copyright(c) 2013 - 2015 Intel Mobile Communications GmbH
 * Copyright(c) 2016 Intel Deutschland GmbH
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *  * Neither the name Intel Corporation nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*-
 * Copyright (c) 2007-2010 Damien Bergamini <damien.bergamini@free.fr>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */


// Native port; provenance and selected BSD alternatives are recorded in upstream/SOURCE.json.
#include "boot8260.h"
#include "upstream/iwm-registers.h"

namespace wifi
{
namespace protocol
{
using u8 = uint8_t;
using __le16 = uint16_t;
using __le32 = uint32_t;
using __le64 = uint64_t;
#define BIT(n) (uint32_t(1) << (n))
#define __packed __attribute__((packed))
#include "upstream/fw/api/alive.h"
#undef __packed
}

static uint32_t read32(const uint8_t *data)
{
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
}

static void write16(uint8_t *data, uint16_t value)
{
    data[0] = uint8_t(value);
    data[1] = uint8_t(value >> 8);
}

static void write32(uint8_t *data, uint32_t value)
{
    write16(data, uint16_t(value));
    write16(data + 2, uint16_t(value >> 16));
}

constexpr unsigned TFD_BYTES = 128;
constexpr unsigned TFD_COUNT = 256;
constexpr unsigned COMMAND_BUFFER_BYTES = 4092;
constexpr unsigned STATION_QUEUE = IWM_DQA_MIN_MGMT_QUEUE;
constexpr unsigned FRAME_HEADER_BYTES = 24;
constexpr unsigned MAX_FRAME_BYTES = FRAME_HEADER_BYTES + 2304 + 16; // With software CCMP.
constexpr uint32_t RX_CAUSES = IWM_CSR_INT_BIT_FH_RX | IWM_CSR_INT_BIT_SW_RX | IWM_CSR_INT_BIT_RX_PERIODIC;
constexpr uint32_t FAULT_CAUSES = IWM_CSR_INT_BIT_HW_ERR | IWM_CSR_INT_BIT_SW_ERR;

struct __attribute__((packed)) TxCommand
{
    uint16_t length, offload_assist;
    uint32_t flags, scratch, rate;
    uint8_t station, security, rate_index, reserved;
    uint8_t key[16];
    uint32_t reserved2, lifetime, scratch_address;
    uint8_t scratch_address_high, rts_retries, data_retries, tid;
    uint16_t power_timeout, reserved3;
};
static_assert(sizeof(TxCommand) == 56 && __builtin_offsetof(TxCommand, scratch) == 8);

static void set_transfer_buffer(uint8_t *descriptor, unsigned slot, uint32_t address, unsigned bytes)
{
    auto *segment = descriptor + 4 + slot * 6;
    write32(segment, address);
    // All transport buffers are currently allocated below 4 GiB.
    write16(segment + 4, uint16_t(bytes << 4));
}

bool Boot8260::allocate(DmaBuffer &buffer, size_t bytes, size_t alignment)
{
    if (!allocator_.allocate(allocator_.context, bytes, alignment, 0xffffffffULL, &buffer)) return false;
    if (!buffer.data || buffer.bytes < bytes || !buffer.physical || buffer.physical > 0xffffffffULL ||
        bytes - 1 > 0xffffffffULL - buffer.physical || (buffer.physical & (alignment - 1)))
    {
        allocator_.release(allocator_.context, &buffer);
        buffer = {};
        return false;
    }
    __builtin_memset(buffer.data, 0, bytes);
    return true;
}

bool Boot8260::allocate_queues()
{
    if (!allocate(rx_ring_, 256 * sizeof(uint32_t), 256) || !allocate(rx_status_, 16, 16) ||
        !allocate(keep_warm_, 4096, 16) || !allocate(firmware_dma_, IWM_FH_MEM_TB_MAX_LENGTH, 4096))
        return false;
    auto *descriptors = static_cast<uint32_t *>(rx_ring_.data);
    for (unsigned i = 0; i < 256; ++i)
    {
        if (!allocate(rx_buffers_[i], 4096, 256)) return false;
        descriptors[i] = uint32_t(rx_buffers_[i].physical >> 8);
    }
    for (auto &ring : tx_rings_)
        if (!allocate(ring, TFD_COUNT * TFD_BYTES, 256)) return false;
    allocated_ = true;
    return true;
}

void Boot8260::release_buffers()
{
    for (auto &block : paging_)
        if (block.data)
        {
            allocator_.release(allocator_.context, &block);
            block = {};
        }
    for (auto &ring : tx_rings_)
        if (ring.data)
        {
            allocator_.release(allocator_.context, &ring);
            ring = {};
        }
    for (auto &buffer : rx_buffers_)
        if (buffer.data)
        {
            allocator_.release(allocator_.context, &buffer);
            buffer = {};
        }
    DmaBuffer *buffers[] = {&rx_ring_, &rx_status_, &keep_warm_, &firmware_dma_, &scheduler_dma_, &command_dma_,
                            &frame_dma_};
    for (auto *buffer : buffers)
        if (buffer->data)
        {
            allocator_.release(allocator_.context, buffer);
            *buffer = {};
        }
    allocated_ = false;
}

bool Boot8260::peripheral_bits(uint32_t address, uint32_t set, uint32_t clear)
{
    uint32_t value;
    hardware_error_ = transport_.read_peripheral(address, &value);
    if (hardware_error_ != HardwareError::None) return false;
    if (unreadable_register(value))
    {
        hardware_error_ = HardwareError::DeviceGone;
        return false;
    }
    hardware_error_ = transport_.write_peripheral(address, (value & ~clear) | set);
    return hardware_error_ == HardwareError::None;
}

void Boot8260::report_progress() const
{
    if (progress_handler_) progress_handler_(progress_context_, progress_);
}

BootError Boot8260::configure_revision(uint32_t phy_config)
{
    progress_.revision = transport_.read_csr(IWM_CSR_HW_REV);
    if (unreadable_register(progress_.revision))
    {
        hardware_error_ = HardwareError::DeviceGone;
        return BootError::Hardware;
    }

    // The 8000 family moved the MAC step to bits 0-1 and removed MAC dash.
    // AUX_MISC distinguishes C silicon even if CSR_HW_REV reports another step.
    progress_.mac_step = IWM_CSR_HW_REV_STEP(progress_.revision << 2);
    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    if (peripheral_bits(IWM_WFPM_CTRL_REG, IWM_ENABLE_WFPM))
        hardware_error_ = transport_.read_peripheral(IWM_AUX_MISC_REG, &progress_.aux_misc);
    transport_.release_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    if (unreadable_register(progress_.aux_misc))
    {
        hardware_error_ = HardwareError::DeviceGone;
        return BootError::Hardware;
    }
    constexpr uint32_t C_STEP = 2;
    if (((progress_.aux_misc >> IWM_HW_STEP_LOCATION_BITS) & 0xfU) == 3) progress_.mac_step = C_STEP;

    uint32_t value = transport_.read_csr(IWM_CSR_HW_IF_CONFIG_REG);
    if (unreadable_register(value))
    {
        hardware_error_ = HardwareError::DeviceGone;
        return BootError::Hardware;
    }
    const uint32_t mask = IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_DASH | IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_STEP |
                          IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_TYPE | IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_STEP |
                          IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_DASH | IWM_CSR_HW_IF_CONFIG_REG_BIT_RADIO_SI |
                          IWM_CSR_HW_IF_CONFIG_REG_BIT_MAC_SI;
    value &= ~mask;
    value |= progress_.mac_step << IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_STEP;
    value |= ((phy_config & IWM_FW_PHY_CFG_RADIO_TYPE) >> IWM_FW_PHY_CFG_RADIO_TYPE_POS)
              << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_TYPE;
    value |= ((phy_config & IWM_FW_PHY_CFG_RADIO_STEP) >> IWM_FW_PHY_CFG_RADIO_STEP_POS)
              << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_STEP;
    value |= ((phy_config & IWM_FW_PHY_CFG_RADIO_DASH) >> IWM_FW_PHY_CFG_RADIO_DASH_POS)
              << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_DASH;
    transport_.write_csr(IWM_CSR_HW_IF_CONFIG_REG, value);
    progress_.interface_config = value;
    report_progress();
    return BootError::None;
}

BootError Boot8260::configure_queues()
{
    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    transport_.write_csr(IWM_FH_MEM_RCSR_CHNL0_CONFIG_REG, 0);
    bool idle = false;
    for (unsigned i = 0; i < 1000; ++i)
    {
        const uint32_t status = transport_.read_csr(IWM_FH_MEM_RSSR_RX_STATUS_REG);
        if (unreadable_register(status))
        {
            transport_.release_nic();
            hardware_error_ = HardwareError::DeviceGone;
            return BootError::Hardware;
        }
        if (status & IWM_FH_RSSR_CHNL0_RX_STATUS_CHNL_IDLE)
        {
            idle = true;
            break;
        }
        transport_.delay_us(10);
    }
    if (!idle)
    {
        transport_.release_nic();
        return BootError::RxIdleTimeout;
    }
    // Publish zeroed rings and buffers before the first DMA-visible pointer.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    published_ = true;
    transport_.write_csr(IWM_FH_MEM_RCSR_CHNL0_RBDCB_WPTR, 0);
    transport_.write_csr(IWM_FH_MEM_RCSR_CHNL0_FLUSH_RB_REQ, 0);
    transport_.write_csr(IWM_FH_RSCSR_CHNL0_RDPTR, 0);
    transport_.write_csr(IWM_FH_RSCSR_CHNL0_RBDCB_WPTR_REG, 0);
    transport_.write_csr(IWM_FH_RSCSR_CHNL0_RBDCB_BASE_REG, uint32_t(rx_ring_.physical >> 8));
    transport_.write_csr(IWM_FH_RSCSR_CHNL0_STTS_WPTR_REG, uint32_t(rx_status_.physical >> 4));
    transport_.write_csr(IWM_FH_MEM_RCSR_CHNL0_CONFIG_REG,
                         IWM_FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL | IWM_FH_RCSR_CHNL0_RX_IGNORE_RXF_EMPTY |
                         IWM_FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_INT_HOST_VAL |
                         (IWM_RX_RB_TIMEOUT << IWM_FH_RCSR_RX_CONFIG_REG_IRQ_RBTH_POS) |
                         IWM_FH_RCSR_RX_CONFIG_REG_VAL_RB_SIZE_4K | (8U << IWM_FH_RCSR_RX_CONFIG_RBDCB_SIZE_POS));
    uint32_t value = transport_.read_csr(IWM_CSR_INT_COALESCING);
    transport_.write_csr(IWM_CSR_INT_COALESCING, (value & ~0xffU) | IWM_HOST_INT_TIMEOUT_DEF);
    transport_.release_nic();
    transport_.write_csr(IWM_FH_RSCSR_CHNL0_WPTR, 8);

    hardware_error_ = transport_.write_peripheral(IWM_SCD_TXFACT, 0);
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    transport_.write_csr(IWM_FH_KW_MEM_ADDR_REG, uint32_t(keep_warm_.physical >> 4));
    for (unsigned q = 0; q < 31; ++q)
        transport_.write_csr(IWM_FH_MEM_CBBC_QUEUE(q), uint32_t(tx_rings_[q].physical >> 8));
    bool configured = peripheral_bits(IWM_SCD_GP_CTRL,
                                       IWM_SCD_GP_CTRL_AUTO_ACTIVE_MODE | IWM_SCD_GP_CTRL_ENABLE_31_QUEUES);
    transport_.release_nic();
    if (!configured) return BootError::Hardware;
    value = transport_.read_csr(IWM_CSR_MAC_SHADOW_REG_CTRL);
    transport_.write_csr(IWM_CSR_MAC_SHADOW_REG_CTRL, value | 0x800fffffU);
    return BootError::None;
}

BootError Boot8260::check_interrupts(uint32_t &causes)
{
    causes = transport_.read_csr(IWM_CSR_INT);
    const uint32_t fh = transport_.read_csr(IWM_CSR_FH_INT_STATUS);
    if (unreadable_register(causes) || unreadable_register(fh))
    {
        hardware_error_ = HardwareError::DeviceGone;
        return BootError::Hardware;
    }
    if ((causes & IWM_CSR_INT_BIT_HW_ERR) || (fh & IWM_CSR_FH_INT_BIT_ERR)) return BootError::DmaFault;
    if (causes & IWM_CSR_INT_BIT_SW_ERR) return BootError::FirmwareFault;
    return BootError::None;
}

BootError Boot8260::load_chunk(uint32_t address, const uint8_t *data, uint32_t bytes)
{
    if (!bytes || bytes > firmware_dma_.bytes) return BootError::InvalidArgument;
    uint32_t pending;
    auto fault = check_interrupts(pending);
    if (fault != BootError::None) return fault;
    __builtin_memcpy(firmware_dma_.data, data, bytes);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    bool extended = address >= IWM_FW_MEM_EXTENDED_START && address <= IWM_FW_MEM_EXTENDED_END;
    if (extended && !peripheral_bits(IWM_LMPM_CHICK, IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE)) return BootError::Hardware;
    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    transport_.write_csr(IWM_CSR_INT, IWM_CSR_INT_BIT_FH_TX);
    transport_.write_csr(IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_TX_MASK);
    transport_.write_csr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL),
                         IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE);
    transport_.write_csr(IWM_FH_SRVC_CHNL_SRAM_ADDR_REG(IWM_FH_SRVC_CHNL), address);
    transport_.write_csr(IWM_FH_TFDIB_CTRL0_REG(IWM_FH_SRVC_CHNL), uint32_t(firmware_dma_.physical));
    transport_.write_csr(IWM_FH_TFDIB_CTRL1_REG(IWM_FH_SRVC_CHNL),
                         (uint32_t(firmware_dma_.physical >> 32) << IWM_FH_MEM_TFDIB_REG1_ADDR_BITSHIFT) | bytes);
    transport_.write_csr(IWM_FH_TCSR_CHNL_TX_BUF_STS_REG(IWM_FH_SRVC_CHNL),
                         (1U << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM) |
                         (1U << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX) |
                         IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID);
    transport_.write_csr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL),
                         IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
                         IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE |
                         IWM_FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD);
    transport_.release_nic();

    BootError error = BootError::FirmwareTransferTimeout;
    uint64_t started = transport_.now_us();
    for (unsigned i = 0; i < 1000; ++i)
    {
        fault = check_interrupts(pending);
        if (fault != BootError::None)
        {
            error = fault;
            break;
        }
        if (pending & IWM_CSR_INT_BIT_FH_TX)
        {
            transport_.write_csr(IWM_CSR_INT, IWM_CSR_INT_BIT_FH_TX);
            transport_.write_csr(IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_TX_MASK);
            error = BootError::None;
            break;
        }
        if (transport_.now_us() - started >= 1000000) break;
        transport_.delay_us(1000);
    }
    if (error == BootError::None && extended &&
        !peripheral_bits(IWM_LMPM_CHICK, 0, IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE))
        error = BootError::Hardware;
    return error;
}

BootError Boot8260::load_cpu(const FirmwareImage &image, unsigned cpu, unsigned &cursor)
{
    unsigned count = 0;
    for (; cursor < image.count; ++cursor)
    {
        const auto &section = image.sections[cursor];
        if (section.offset == CPU_SEPARATOR || section.offset == PAGING_SEPARATOR) break;
        progress_.stage = BootStage8260::Transfer;
        progress_.cpu = cpu + 1;
        progress_.section = cursor;
        progress_.destination = section.offset;
        progress_.bytes = section.length;
        if (++count > 16 || !section.length || !section.data) return BootError::InvalidArgument;
        report_progress();
        for (uint32_t offset = 0; offset < section.length;)
        {
            uint32_t bytes = section.length - offset;
            if (bytes > IWM_FH_MEM_TB_MAX_LENGTH) bytes = IWM_FH_MEM_TB_MAX_LENGTH;
            progress_.destination = section.offset + offset;
            progress_.bytes = bytes;
            auto error = load_chunk(progress_.destination, section.data + offset, bytes);
            if (error != BootError::None) return error;
            offset += bytes;
        }
        progress_.stage = BootStage8260::Commit;
        hardware_error_ = transport_.acquire_nic();
        if (hardware_error_ != HardwareError::None) return BootError::Hardware;
        uint32_t status = transport_.read_csr(IWM_FH_UCODE_LOAD_STATUS);
        transport_.write_csr(IWM_FH_UCODE_LOAD_STATUS, status | (((1U << count) - 1U) << (cpu * 16)));
        transport_.release_nic();
    }
    if (!count) return BootError::InvalidArgument;
    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    if (cpu)
        transport_.write_csr(IWM_CSR_INT_MASK, RX_CAUSES | FAULT_CAUSES | IWM_CSR_INT_BIT_ALIVE);
    transport_.write_csr(IWM_FH_UCODE_LOAD_STATUS, cpu ? 0xffffffffU : 0xffffU);
    transport_.release_nic();
    return BootError::None;
}

BootError Boot8260::drain_rx(bool &alive_received)
{
    auto *status = static_cast<uint16_t *>(rx_status_.data);
    unsigned completed = __atomic_load_n(status, __ATOMIC_ACQUIRE) & 255U;
    if (rx_cursor_ == completed) return BootError::None;
    while (rx_cursor_ != completed)
    {
        const auto *buffer = static_cast<const uint8_t *>(rx_buffers_[rx_cursor_].data);
        for (size_t offset = 0; offset + 8 <= 4096;)
        {
            const uint8_t *packet = buffer + offset;
            uint32_t flags = read32(packet);
            uint16_t id = uint16_t(packet[4]) | uint16_t(packet[5]) << 8;
            if ((!id && !packet[6] && !(packet[7] & 0x7f)) || flags == IWM_FH_RSCSR_FRAME_INVALID) break;
            uint32_t length = flags & IWM_FH_RSCSR_FRAME_SIZE_MSK;
            if (length < 4 || length > 4096 - offset - 4) return BootError::MalformedRx;
            RxNotification notification = {id, uint16_t(packet[6] | uint16_t(packet[7]) << 8), packet + 8, length - 4};
            if (id == IWM_ALIVE)
            {
                using namespace protocol;
                alive_bytes_ = notification.bytes;
                if (notification.bytes >= sizeof(uint16_t))
                    alive_status_ = uint16_t(notification.data[0] | uint16_t(notification.data[1]) << 8);
                if (notification.bytes != sizeof(iwl_alive_ntf_v3)) return BootError::MalformedRx;
                const uint8_t *body = notification.data;
                if (alive_status_ != IWM_ALIVE_STATUS_OK) return BootError::FirmwareRejected;
                size_t lmac = __builtin_offsetof(iwl_alive_ntf_v3, lmac_data);
                size_t umac = __builtin_offsetof(iwl_alive_ntf_v3, umac_data);
                size_t debug = lmac + __builtin_offsetof(iwl_lmac_alive, dbg_ptrs);
                alive_.scheduler_base = read32(body + debug + __builtin_offsetof(iwl_lmac_debug_addrs, scd_base_ptr));
                alive_.lmac_error = read32(body + debug + __builtin_offsetof(iwl_lmac_debug_addrs, error_event_table_ptr));
                alive_.umac_error = read32(body + umac + __builtin_offsetof(iwl_umac_alive, dbg_ptrs) +
                                          __builtin_offsetof(iwl_umac_debug_addrs, error_info_addr));
                alive_.version_major = read32(body + lmac + __builtin_offsetof(iwl_lmac_alive, ucode_major));
                alive_.version_minor = read32(body + lmac + __builtin_offsetof(iwl_lmac_alive, ucode_minor));
                alive_received = true;
            }
            if (!handle_command_reply(notification) && !handle_tx_reply(notification) && handler_)
                handler_(handler_context_, notification);
            offset += (size_t(length) + 4 + IWM_FH_RSCSR_FRAME_ALIGN - 1) & ~(size_t(IWM_FH_RSCSR_FRAME_ALIGN) - 1);
        }
        // Erase stale packet sentinels while this closed buffer belongs to the
        // CPU, before returning credits to the device in groups of eight.
        __builtin_memset(rx_buffers_[rx_cursor_].data, 0, 4096);
        rx_cursor_ = (rx_cursor_ + 1) & 255U;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    transport_.write_csr(IWM_FH_RSCSR_CHNL0_WPTR, ((completed + 255U) & 255U) & ~7U);
    return BootError::None;
}

BootError Boot8260::receive(bool &alive_received)
{
    uint32_t status;
    auto error = check_interrupts(status);
    if (error != BootError::None) return error;
    constexpr uint32_t ack = RX_CAUSES | IWM_CSR_INT_BIT_ALIVE;
    if (status & ack) transport_.write_csr(IWM_CSR_INT, status & ack);
    if (status & IWM_CSR_INT_BIT_FH_RX) transport_.write_csr(IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_RX_MASK);
    return drain_rx(alive_received);
}

BootError Boot8260::poll_rx()
{
    if (!allocated_ || !published_) return BootError::InvalidState;
    bool alive_received = false;
    return receive(alive_received);
}

bool Boot8260::enable_command_queue(uint32_t base)
{
    const unsigned q = command_queue_;
    transport_.write_csr(IWM_HBUS_TARG_WRPTR, q << 8);
    hardware_error_ = transport_.write_peripheral(IWM_SCD_QUEUE_STATUS_BITS(q),
                                                  1U << IWM_SCD_QUEUE_STTS_REG_POS_SCD_ACT_EN);
    if (hardware_error_ != HardwareError::None || !peripheral_bits(IWM_SCD_AGGR_SEL, 0, 1U << q)) return false;
    hardware_error_ = transport_.write_peripheral(IWM_SCD_QUEUE_RDPTR(q), 0);
    if (hardware_error_ != HardwareError::None) return false;

    // All context words were cleared in start_commands(). Configure the
    // scheduler's window and frame limit before making this FIFO active.
    uint32_t limit = (IWM_SCD_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_POS) |
                     (IWM_SCD_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS);
    hardware_error_ = transport_.write_sram(base + IWM_SCD_CONTEXT_QUEUE_OFFSET(q) + 4, limit);
    if (hardware_error_ != HardwareError::None) return false;
    uint32_t active = (1U << IWM_SCD_QUEUE_STTS_REG_POS_ACTIVE) |
                      (IWM_TX_FIFO_CMD << IWM_SCD_QUEUE_STTS_REG_POS_TXF) |
                      (1U << IWM_SCD_QUEUE_STTS_REG_POS_WSL) | IWM_SCD_QUEUE_STTS_REG_MSK;
    hardware_error_ = transport_.write_peripheral(IWM_SCD_QUEUE_STATUS_BITS(q), active);
    return hardware_error_ == HardwareError::None && peripheral_bits(IWM_SCD_EN_CTRL, 1U << q);
}

BootError Boot8260::start_commands(const FirmwareView &firmware)
{
    if (!published_ || !alive_.scheduler_base || scheduler_dma_.data || command_dma_.data)
        return BootError::InvalidState;
    if (!allocate(scheduler_dma_, sizeof(uint16_t) * IWM_TFD_QUEUE_BC_SIZE * IWM_MAX_QUEUES, 1024) ||
        !allocate(command_dma_, COMMAND_BUFFER_BYTES, 4096))
        return BootError::DmaAllocation;

    bool dqa = (firmware.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] &
                (1U << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32))) != 0;
    command_queue_ = dqa ? IWM_DQA_CMD_QUEUE : IWM_CMD_QUEUE;
    byte_count_dwords_ = (firmware.flags & IWM_UCODE_TLV_FLAGS_DW_BC_TABLE) != 0;

    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    uint32_t base = 0;
    hardware_error_ = transport_.read_peripheral(IWM_SCD_SRAM_BASE_ADDR, &base);
    bool valid_base = base == alive_.scheduler_base && !(base & 3) &&
                      base <= 0xffffffffU - IWM_SCD_TRANS_TBL_MEM_UPPER_BOUND;
    for (uint32_t offset = IWM_SCD_CONTEXT_MEM_LOWER_BOUND;
         valid_base && hardware_error_ == HardwareError::None && offset < IWM_SCD_TRANS_TBL_MEM_UPPER_BOUND;
         offset += 4)
        hardware_error_ = transport_.write_sram(base + offset, 0);

    if (!valid_base || hardware_error_ != HardwareError::None)
    {
        transport_.release_nic();
        return hardware_error_ == HardwareError::None ? BootError::FirmwareRejected : BootError::Hardware;
    }

    __atomic_thread_fence(__ATOMIC_RELEASE);
    hardware_error_ = transport_.write_peripheral(IWM_SCD_DRAM_BASE_ADDR, uint32_t(scheduler_dma_.physical >> 10));
    if (hardware_error_ == HardwareError::None) hardware_error_ = transport_.write_peripheral(IWM_SCD_CHAINEXT_EN, 0);
    if (hardware_error_ == HardwareError::None && enable_command_queue(base))
        hardware_error_ = transport_.write_peripheral(IWM_SCD_TXFACT, 0xff);
    if (hardware_error_ == HardwareError::None)
    {
        for (unsigned ch = 0; ch < IWM_FH_TCSR_CHNL_NUM; ++ch)
            transport_.write_csr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(ch),
                                 IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
                                 IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE);
        uint32_t chicken = transport_.read_csr(IWM_FH_TX_CHICKEN_BITS_REG);
        transport_.write_csr(IWM_FH_TX_CHICKEN_BITS_REG, chicken | IWM_FH_TX_CHICKEN_BITS_SCD_AUTO_RETRY_EN);
    }
    transport_.release_nic();
    commands_ready_ = hardware_error_ == HardwareError::None;
    command_cursor_ = 0;
    return commands_ready_ ? BootError::None : BootError::Hardware;
}

bool Boot8260::handle_command_reply(const RxNotification &packet)
{
    if (!command_pending_ || packet.sequence != pending_sequence_) return false;

    last_command_.replied = true;
    last_command_.reply_id = packet.id;
    last_command_.reply_bytes = packet.bytes;
    if (packet.id != pending_id_) command_result_ = BootError::CommandRejected;
    else if (pending_reply_)
    {
        if (packet.bytes > pending_reply_->capacity) command_result_ = BootError::ResponseTooLarge;
        else
        {
            if (packet.bytes) __builtin_memcpy(pending_reply_->data, packet.data, packet.bytes);
            pending_reply_->bytes = packet.bytes;
        }
    }
    command_pending_ = false;
    return true;
}

BootError Boot8260::enable_tx_queue(uint8_t station, uint8_t queue, uint8_t fifo, uint8_t tid)
{
    if (!commands_ready_ || command_queue_ != IWM_DQA_CMD_QUEUE) return BootError::InvalidState;
    if (station >= IWM_STATION_COUNT || !queue || queue >= IWM_MAX_QUEUES || fifo >= IWM_TX_FIFO_CMD ||
        tid > IWM_TID_MGMT)
        return BootError::InvalidArgument;
    if (enabled_queues_ & (1U << queue)) return BootError::InvalidState;

    // Set the initial host write pointer before the firmware makes the queue active.
    hardware_error_ = transport_.acquire_nic();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    transport_.write_csr(IWM_HBUS_TARG_WRPTR, uint32_t(queue) << 8);
    transport_.release_nic();

    const struct
    {
        uint8_t token, station, tid, queue, enable, aggregate, fifo, window;
        uint16_t ssn, reserved;
    } command = {0, station, tid, queue, 1, 0, fifo, IWM_FRAME_LIMIT, 0, 0};
    static_assert(sizeof(command) == 12);
    auto error = send_command(IWM_SCD_QUEUE_CFG, &command, sizeof(command));
    if (error == BootError::None) enabled_queues_ |= 1U << queue;
    return error;
}

BootError Boot8260::start_station_tx(uint8_t station)
{
    if (!commands_ready_ || command_queue_ != IWM_DQA_CMD_QUEUE || frame_dma_.data)
        return BootError::InvalidState;
    if (station >= IWM_STATION_COUNT) return BootError::InvalidArgument;
    if (!allocate(frame_dma_, 4 + sizeof(TxCommand) + MAX_FRAME_BYTES, 4096)) return BootError::DmaAllocation;
    auto error = enable_tx_queue(station, STATION_QUEUE, IWM_TX_FIFO_BE, IWM_TID_NON_QOS);
    if (error != BootError::None) return error;
    tx_station_ = station;
    tx_cursor_ = 0;
    tx_ready_ = true;
    return BootError::None;
}

void Boot8260::set_byte_count(unsigned queue, unsigned index, uint16_t length, uint8_t station)
{
    unsigned bytes = length + IWM_TX_CRC_SIZE + IWM_TX_DELIMITER_SIZE;
    if (byte_count_dwords_) bytes = (bytes + 3) / 4;
    auto *counts = static_cast<uint16_t *>(scheduler_dma_.data) + queue * IWM_TFD_QUEUE_BC_SIZE;
    counts[index] = uint16_t((unsigned(station) << 12) | bytes);
    if (index < IWM_TFD_QUEUE_SIZE_BC_DUP) counts[TFD_COUNT + index] = counts[index];
}

bool Boot8260::handle_tx_reply(const RxNotification &packet)
{
    if (packet.id != IWM_TX_CMD || packet.sequence >> 8 != STATION_QUEUE) return false;
    const uint8_t index = uint8_t(packet.sequence);
    if (!tx_pending_ || uint8_t(index + 1) != tx_cursor_)
    {
        ++tx_radio_.unexpected;
        return true;
    }

    // One non-aggregated MPDU, followed by the scheduler's next sequence number.
    constexpr unsigned status_offset = 36, ssn_offset = 40;
    if (packet.bytes < ssn_offset + 4 || packet.data[0] != 1 || uint8_t(read32(packet.data + ssn_offset)) != tx_cursor_)
    {
        ++tx_radio_.malformed;
        commands_ready_ = tx_ready_ = false;
        tx_result_ = BootError::MalformedRx;
    }
    else
    {
        unsigned status = packet.data[status_offset] & IWM_TX_STATUS_MSK;
        ++tx_radio_.replied;
        tx_radio_.last_status = status;
        tx_result_ = status == IWM_TX_STATUS_SUCCESS || status == IWM_TX_STATUS_DIRECT_DONE ?
                         BootError::None : BootError::TxRejected;
        if (tx_result_ == BootError::TxRejected)
        {
            ++tx_radio_.rejected;
            tx_radio_.last_rejected = status;
        }
    }
    tx_pending_ = false;
    return true;
}

BootError Boot8260::send_frame(const uint8_t *frame, size_t bytes, uint32_t rate_flags)
{
    if (!tx_ready_ || !commands_ready_ || tx_pending_ || command_pending_) return BootError::InvalidState;
    // Station mode uses a three-address, non-QoS header.
    if (!frame || bytes < FRAME_HEADER_BYTES || bytes > MAX_FRAME_BYTES || !rate_flags ||
        (frame[0] != 0x08 && (frame[0] & 0x0f)) || (frame[1] & 3) > 1)
        return BootError::InvalidArgument;
    if (!transport_.radio_enabled()) return BootError::RadioDisabled;

    const unsigned index = tx_cursor_;
    auto *buffer = static_cast<uint8_t *>(frame_dma_.data);
    buffer[0] = IWM_TX_CMD;
    buffer[1] = 0;
    buffer[2] = uint8_t(index);
    buffer[3] = STATION_QUEUE;
    bool management = !(frame[0] & 0x0c);
    TxCommand command = {};
    command.length = uint16_t(bytes);
    command.flags = IWM_TX_CMD_FLG_BT_DIS | IWM_TX_CMD_FLG_SEQ_CTL;
    if (!(frame[4] & 1)) command.flags |= IWM_TX_CMD_FLG_ACK;
    command.rate = rate_flags;
    command.station = tx_station_;
    command.lifetime = IWM_TX_CMD_LIFE_TIME_INFINITE;
    command.scratch_address = uint32_t(frame_dma_.physical + 4 + __builtin_offsetof(TxCommand, scratch));
    command.rts_retries = IWM_RTS_DFAULT_RETRY_LIMIT;
    command.data_retries = management ? IWM_MGMT_DFAULT_RETRY_LIMIT : IWM_LOW_RETRY_LIMIT;
    command.tid = management ? IWM_MAX_TID_COUNT : IWM_TID_NON_QOS;
    command.power_timeout = management ? (frame[0] == 0 ? 3 : 2) : 0;
    __builtin_memcpy(buffer + 4, &command, sizeof(command));
    __builtin_memcpy(buffer + 4 + sizeof(command), frame, bytes);

    constexpr unsigned first_segment = 16; // Header and firmware-written TX scratch.
    constexpr unsigned command_bytes = 4 + sizeof(TxCommand) + FRAME_HEADER_BYTES;
    auto *descriptor = static_cast<uint8_t *>(tx_rings_[STATION_QUEUE].data) + index * TFD_BYTES;
    __builtin_memset(descriptor, 0, TFD_BYTES);
    descriptor[3] = bytes > FRAME_HEADER_BYTES ? 3 : 2;
    const auto address = uint32_t(frame_dma_.physical);
    set_transfer_buffer(descriptor, 0, address, first_segment);
    set_transfer_buffer(descriptor, 1, address + first_segment, command_bytes - first_segment);
    if (bytes > FRAME_HEADER_BYTES)
        set_transfer_buffer(descriptor, 2, address + command_bytes, unsigned(bytes - FRAME_HEADER_BYTES));
    set_byte_count(STATION_QUEUE, index, uint16_t(bytes), tx_station_);
    tx_pending_ = true;
    ++tx_cursor_;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    transport_.write_csr(IWM_HBUS_TARG_WRPTR, (STATION_QUEUE << 8) | tx_cursor_);

    constexpr uint32_t fast_poll_us = 100, fast_window_us = 800, slow_poll_us = 1000, timeout_us = 1000000;
    // A 1 ms sleep waits on the kernel timer and may take several milliseconds.
    // Check short data frames (e.g. TCP ACKs) briefly before sleeping so that
    // the next packet can reuse the only frame DMA buffer as soon as it is free.
    const bool fast_poll = !management && bytes <= 256;
    const uint64_t start = transport_.now_us();
    auto error = BootError::TxTimeout;
    for (unsigned attempts = 0; attempts <= timeout_us / slow_poll_us + fast_window_us / fast_poll_us; ++attempts)
    {
        auto poll = poll_rx();
        if (poll != BootError::None)
        {
            error = poll;
            break;
        }
        if (!tx_pending_) return tx_result_;
        const uint64_t elapsed = transport_.now_us() - start;
        if (elapsed >= timeout_us) break;
        if (fast_poll && elapsed < fast_window_us && attempts < fast_window_us / fast_poll_us)
            transport_.delay_us(fast_poll_us);
        else transport_.delay_us(slow_poll_us);
    }
    // The producer cannot overwrite scratch or payload after a missed completion.
    commands_ready_ = tx_ready_ = tx_pending_ = false;
    return error;
}

BootError Boot8260::configure_paging(const FirmwareView &firmware, ImageType image)
{
    if (!commands_ready_ || paging_[0].data) return BootError::InvalidState;
    if (unsigned(image) >= 3) return BootError::InvalidArgument;
    if (!firmware.paging_bytes) return BootError::None;
    if (firmware.paging_bytes > IWM_MAX_PAGING_IMAGE_SIZE || firmware.paging_bytes % IWM_FW_PAGING_SIZE)
        return BootError::InvalidArgument;
    const auto &sections = firmware.images[unsigned(image)];
    if (sections.count > MAX_FIRMWARE_SECTIONS) return BootError::InvalidArgument;
    unsigned separator = 0;
    while (separator < sections.count && sections.sections[separator].offset != PAGING_SEPARATOR) ++separator;
    if (sections.count != separator + 3) return BootError::InvalidArgument;
    const auto &css = sections.sections[separator + 1];
    const auto &data = sections.sections[separator + 2];
    if (!css.data || !css.length || css.length > IWM_FW_PAGING_SIZE || !data.data || data.length != firmware.paging_bytes)
        return BootError::InvalidArgument;

    static_assert(sizeof(paging_) / sizeof(paging_[0]) == IWM_NUM_OF_FW_PAGING_BLOCKS);
    struct
    {
        uint32_t flags, block_size, block_count;
        uint32_t addresses[IWM_NUM_OF_FW_PAGING_BLOCKS];
    } command = {};
    const unsigned pages = data.length / IWM_FW_PAGING_SIZE;
    command.block_count = (pages + IWM_NUM_OF_PAGE_PER_GROUP - 1) / IWM_NUM_OF_PAGE_PER_GROUP;
    unsigned last_pages = pages - (command.block_count - 1) * IWM_NUM_OF_PAGE_PER_GROUP;
    command.flags = IWM_PAGING_CMD_IS_SECURED | IWM_PAGING_CMD_IS_ENABLED |
                    (last_pages << IWM_PAGING_CMD_NUM_OF_PAGES_IN_LAST_GRP_POS);
    command.block_size = IWM_BLOCK_2_EXP_SIZE;

    if (!allocate(paging_[0], IWM_FW_PAGING_SIZE, IWM_FW_PAGING_SIZE)) return BootError::DmaAllocation;
    __builtin_memcpy(paging_[0].data, css.data, css.length);
    command.addresses[0] = uint32_t(paging_[0].physical >> IWM_PAGE_2_EXP_SIZE);
    for (unsigned i = 0; i < command.block_count; ++i)
    {
        auto &block = paging_[i + 1];
        if (!allocate(block, IWM_PAGING_BLOCK_SIZE, IWM_FW_PAGING_SIZE)) return BootError::DmaAllocation;
        size_t offset = i * IWM_PAGING_BLOCK_SIZE;
        size_t copy = data.length - offset;
        if (copy > IWM_PAGING_BLOCK_SIZE) copy = IWM_PAGING_BLOCK_SIZE;
        __builtin_memcpy(block.data, data.data + offset, copy);
        command.addresses[i + 1] = uint32_t(block.physical >> IWM_PAGE_2_EXP_SIZE);
    }
    // The firmware can access these blocks after the doorbell, even when the
    // reply is lost. Their lifetime follows the transport's other DMA rings.
    return send_command(IWM_FW_PAGING_BLOCK_CMD | (IWM_LONG_GROUP << 8), &command, sizeof(command));
}

BootError Boot8260::send_command(uint32_t id, const void *payload, size_t bytes, CommandReply *reply)
{
    if (!commands_ready_ || command_pending_) return BootError::InvalidState;
    uint8_t group = uint8_t(id >> 8);
    size_t header_bytes = group ? 8 : 4;
    if (!(id & 0xffff) || (id >> 24) || (!group && (id >> 16)) || (bytes && !payload) ||
        bytes > COMMAND_BUFFER_BYTES - header_bytes || (reply && reply->capacity && !reply->data))
        return BootError::InvalidArgument;
    if (reply) reply->bytes = 0;

    const unsigned index = command_cursor_;
    auto *command = static_cast<uint8_t *>(command_dma_.data);
    command[0] = uint8_t(id);
    command[1] = group;
    command[2] = uint8_t(index);
    command[3] = uint8_t(command_queue_);
    if (group)
    {
        write16(command + 4, uint16_t(bytes));
        command[6] = 0;
        command[7] = uint8_t(id >> 16);
    }
    if (bytes) __builtin_memcpy(command + header_bytes, payload, bytes);

    auto *descriptor = static_cast<uint8_t *>(tx_rings_[command_queue_].data) + index * TFD_BYTES;
    __builtin_memset(descriptor, 0, TFD_BYTES);
    descriptor[3] = 1;
    set_transfer_buffer(descriptor, 0, uint32_t(command_dma_.physical), unsigned(header_bytes + bytes));
    set_byte_count(command_queue_, index, 0, 0);

    command_result_ = BootError::None;
    command_pending_ = true;
    pending_sequence_ = uint16_t((command_queue_ << 8) | index);
    pending_id_ = uint16_t(id);
    last_command_ = {id, pending_sequence_, 0, 0, false};
    pending_reply_ = reply;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    command_cursor_ = (index + 1) & (TFD_COUNT - 1);
    transport_.write_csr(IWM_HBUS_TARG_WRPTR, (command_queue_ << 8) | command_cursor_);

    uint64_t start = transport_.now_us();
    auto error = BootError::CommandTimeout;
    for (unsigned attempts = 0; attempts < 1000; ++attempts)
    {
        auto poll = poll_rx();
        if (poll != BootError::None)
        {
            error = poll;
            break;
        }
        if (!command_pending_)
        {
            pending_reply_ = nullptr;
            return command_result_;
        }
        if (transport_.now_us() - start >= 1000000) break;
        transport_.delay_us(1000);
    }
    commands_ready_ = false;
    command_pending_ = false;
    pending_reply_ = nullptr;
    return error;
}

BootError Boot8260::wait_alive()
{
    uint64_t started = transport_.now_us();
    for (unsigned i = 0; i < 1000; ++i)
    {
        bool alive_received = false;
        auto error = receive(alive_received);
        if (error != BootError::None) return error;
        if (alive_received) return BootError::None;
        if (transport_.now_us() - started >= 1000000) break;
        transport_.delay_us(1000);
    }
    return BootError::AliveTimeout;
}

BootError Boot8260::boot(const FirmwareView &firmware, ImageType image)
{
    if (transport_.family() != DeviceFamily::Intel8000) return BootError::UnsupportedDevice;
    if (!allocator_.allocate || !allocator_.release || unsigned(image) >= 3 || firmware.cpus != 2)
        return BootError::InvalidArgument;
    const auto &sections = firmware.images[unsigned(image)];
    if (!sections.count || sections.count > MAX_FIRMWARE_SECTIONS) return BootError::InvalidArgument;
    if (allocated_ || published_) return BootError::InvalidState;
    progress_ = {};
    progress_.image = image;
    progress_.stage = BootStage8260::Power;
    last_command_ = {};
    alive_bytes_ = alive_status_ = 0;
    if (!allocate_queues())
    {
        release_buffers();
        return BootError::DmaAllocation;
    }
    alive_ = {};
    rx_cursor_ = 0;
    hardware_error_ = transport_.initialize();
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    progress_.stage = BootStage8260::Revision;
    auto error = configure_revision(firmware.phy_config);
    if (error != BootError::None) return error;
    progress_.stage = BootStage8260::Queues;
    error = configure_queues();
    if (error != BootError::None) return error;
    // Keep any fault from powering the queues visible before clearing the
    // interrupt latch for the first firmware transfer.
    uint32_t pending;
    error = check_interrupts(pending);
    if (error != BootError::None) return error;
    transport_.write_csr(IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
    transport_.write_csr(IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_DRV_GP1_BIT_CMD_BLOCKED);
    transport_.write_csr(IWM_CSR_INT, 0xffffffffU);
    // Enable causes on the adapter; PCI delivery is disabled and the worker
    // polls the latches. Switch to RX/ALIVE causes before the final CPU commit.
    transport_.write_csr(IWM_CSR_INT_MASK, IWM_CSR_INT_BIT_FH_TX | FAULT_CAUSES);
    transport_.write_csr(IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
    transport_.write_csr(IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
    progress_.stage = BootStage8260::ReleaseCpu;
    hardware_error_ = transport_.write_peripheral(IWM_RELEASE_CPU_RESET, IWM_RELEASE_CPU_RESET_BIT);
    if (hardware_error_ != HardwareError::None) return BootError::Hardware;
    error = check_interrupts(pending);
    if (error != BootError::None) return error;
    unsigned cursor = 0;
    error = load_cpu(sections, 0, cursor);
    if (error != BootError::None) return error;
    if (cursor >= sections.count || sections.sections[cursor].offset != CPU_SEPARATOR) return BootError::InvalidArgument;
    ++cursor;
    error = load_cpu(sections, 1, cursor);
    if (error != BootError::None) return error;
    progress_.stage = BootStage8260::WaitAlive;
    error = wait_alive();
    if (error == BootError::None)
    {
        progress_.stage = BootStage8260::Ready;
        report_progress();
    }
    return error;
}

BootRegisters8260 Boot8260::registers()
{
    BootRegisters8260 result = {};
    result.csr_int = transport_.read_csr(IWM_CSR_INT);
    result.csr_mask = transport_.read_csr(IWM_CSR_INT_MASK);
    result.fh_int = transport_.read_csr(IWM_CSR_FH_INT_STATUS);
    result.gp_control = transport_.read_csr(IWM_CSR_GP_CNTRL);
    result.reset = transport_.read_csr(IWM_CSR_RESET);
    result.firmware_dma = firmware_dma_.physical;
    result.rx_ring_dma = rx_ring_.physical;
    result.rx_status_dma = rx_status_.physical;
    if (rx_status_.data)
    {
        const auto *status = static_cast<const uint16_t *>(rx_status_.data);
        result.rx_closed = __atomic_load_n(status, __ATOMIC_ACQUIRE) & 0xfffU;
        result.rx_finished = __atomic_load_n(status + 2, __ATOMIC_ACQUIRE) & 0xfffU;
    }
    result.rx_cursor = rx_cursor_;
    result.alive_bytes = alive_bytes_;
    result.alive_status = alive_status_;
    if (unreadable_register(result.csr_int) || unreadable_register(result.gp_control))
    {
        result.peripheral_error = HardwareError::DeviceGone;
        return result;
    }
    result.peripheral_error = transport_.acquire_nic();
    if (result.peripheral_error != HardwareError::None) return result;
    result.firmware_load = transport_.read_csr(IWM_FH_UCODE_LOAD_STATUS);
    result.service_config = transport_.read_csr(IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL));
    result.service_status = transport_.read_csr(IWM_FH_TCSR_CHNL_TX_BUF_STS_REG(IWM_FH_SRVC_CHNL));
    result.service_address = transport_.read_csr(IWM_FH_SRVC_CHNL_SRAM_ADDR_REG(IWM_FH_SRVC_CHNL));
    result.service_source = transport_.read_csr(IWM_FH_TFDIB_CTRL0_REG(IWM_FH_SRVC_CHNL));
    result.service_control = transport_.read_csr(IWM_FH_TFDIB_CTRL1_REG(IWM_FH_SRVC_CHNL));
    result.fh_tx_error = transport_.read_csr(IWM_FH_TSSR_TX_ERROR_REG);
    result.fh_tx_status = transport_.read_csr(IWM_FH_TSSR_TX_STATUS_REG);
    result.rx_read = transport_.read_csr(IWM_FH_RSCSR_CHNL0_RDPTR);
    result.rx_write = transport_.read_csr(IWM_FH_RSCSR_CHNL0_RBDCB_WPTR_REG);
    result.peripheral_error = transport_.read_peripheral(IWM_SB_CPU_1_STATUS, &result.cpu1);
    if (result.peripheral_error == HardwareError::None)
        result.peripheral_error = transport_.read_peripheral(IWM_SB_CPU_2_STATUS, &result.cpu2);
    transport_.release_nic();
    return result;
}

HardwareError Boot8260::shutdown()
{
    commands_ready_ = false;
    command_pending_ = false;
    tx_ready_ = tx_pending_ = false;
    pending_reply_ = nullptr;
    auto error = transport_.stop();
    if (error == HardwareError::None || !published_)
    {
        release_buffers();
        published_ = false;
        alive_ = {};
        enabled_queues_ = 0;
    }
    return error;
}

const char *boot_error_string(BootError error)
{
    switch (error)
    {
    case BootError::None: return "ok";
    case BootError::InvalidArgument: return "invalid firmware image or DMA arguments";
    case BootError::InvalidState: return "transport still owns DMA buffers";
    case BootError::UnsupportedDevice: return "device requires a different transport";
    case BootError::DmaAllocation: return "DMA allocation failed";
    case BootError::Hardware: return "hardware handshake failed";
    case BootError::RxIdleTimeout: return "RX DMA idle timeout";
    case BootError::FirmwareTransferTimeout: return "firmware DMA transfer timed out";
    case BootError::DmaFault: return "PCIe flow handler DMA error";
    case BootError::FirmwareFault: return "firmware reported a software error";
    case BootError::MalformedRx: return "invalid firmware RX notification";
    case BootError::FirmwareRejected: return "firmware rejected the image";
    case BootError::AliveTimeout: return "firmware ALIVE notification timed out";
    case BootError::CommandTimeout: return "firmware command timed out";
    case BootError::CommandRejected: return "firmware rejected the command";
    case BootError::ResponseTooLarge: return "firmware response exceeds the receive buffer";
    case BootError::TxTimeout: return "802.11 transmission timed out";
    case BootError::TxRejected: return "802.11 transmission failed";
    case BootError::RadioDisabled: return "radio disabled by hardware switch";
    case BootError::InvalidNvm: return "invalid or missing adapter NVM data";
    case BootError::InvalidCalibration: return "invalid PHY calibration data";
    case BootError::CalibrationTimeout: return "INIT calibration did not complete";
    case BootError::InvalidRegulatoryProfile: return "firmware did not provide a valid regulatory profile";
    case BootError::UnsupportedScanApi: return "unsupported firmware scan interface";
    case BootError::NoScanChannels: return "no permitted scan channels";
    case BootError::ScanTimeout: return "firmware did not complete the scan";
    case BootError::ScanFailed: return "firmware aborted the scan";
    case BootError::AssociationTimeout: return "access point did not complete association";
    case BootError::AssociationRejected: return "access point rejected association";
    case BootError::Disconnected: return "station lost the association";
    case BootError::WpaTimeout: return "WPA2 handshake timed out";
    case BootError::WpaFailed: return "WPA2 security negotiation failed";
    }
    return "unknown boot error";
}

const char *boot_stage_string(BootStage8260 stage)
{
    switch (stage)
    {
    case BootStage8260::Power: return "NIC power-up";
    case BootStage8260::Revision: return "NIC silicon configuration";
    case BootStage8260::Queues: return "DMA queue setup";
    case BootStage8260::ReleaseCpu: return "release CPU reset";
    case BootStage8260::Transfer: return "firmware section DMA";
    case BootStage8260::Commit: return "firmware section commit";
    case BootStage8260::WaitAlive: return "wait for ALIVE";
    case BootStage8260::Ready: return "firmware running";
    }
    return "unknown boot stage";
}
}
