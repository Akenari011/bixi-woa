/** @file
  Common ACPI header macros for Xiaomi MIX Flip 2 (bixi / SM8750-AB).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef BIXI_ACPI_H_
#define BIXI_ACPI_H_

#include <IndustryStandard/Acpi64.h>

#define BIXI_OEM_ID            { 'X', 'I', 'A', 'O', 'M', 'I' }
#define BIXI_OEM_TABLE_ID      SIGNATURE_64 ('B', 'I', 'X', 'I', '8', '7', '5', '0')
#define BIXI_OEM_REVISION      0x20261231
#define BIXI_CREATOR_ID        SIGNATURE_32 ('B', 'I', 'X', 'I')
#define BIXI_CREATOR_REVISION  0x00000001

#define BIXI_ACPI_HEADER(Signature, TableType, Revision)  \
  {                                                       \
    Signature,                                            \
    sizeof (TableType),                                   \
    Revision,                                             \
    0,                                                    \
    BIXI_OEM_ID,                                          \
    BIXI_OEM_TABLE_ID,                                    \
    BIXI_OEM_REVISION,                                    \
    BIXI_CREATOR_ID,                                      \
    BIXI_CREATOR_REVISION                                 \
  }

#endif
