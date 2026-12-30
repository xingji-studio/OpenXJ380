#pragma once
// SPDX-License-Identifier: Apache-2.0
// Additive capabilities carried in xj_inst_partition_row::flags. Only the
// dual installer can request BIOS publication. No request size/ABI change.
#define XJ_INST_BOOT_REQUIRED  8U
#define XJ_INST_BOOT_AVAILABLE 16U
#define XJ_INST_BOOT_NO_SLOT   32U
#define XJ_INST_BOOT_FOREIGN   64U
#define XJ_INST_BOOT_MBR       128U
#define XJ_INST_INSTALL_DUAL   4U
