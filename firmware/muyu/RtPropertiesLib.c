// SPDX-License-Identifier: BSD-2-Clause-Patent
// Publish UEFI 2.8 EFI_RT_PROPERTIES_TABLE declaring only SetVirtualAddressMap,
// ConvertPointer and ResetSystem, matching the runtime modules in this FD.
#include <PiDxe.h>
#include <Guid/RtPropertiesTable.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>

EFI_STATUS EFIAPI RtPropertiesLibConstructor(IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
    (VOID)ImageHandle;
    (VOID)SystemTable;

    EFI_RT_PROPERTIES_TABLE *Table = AllocateRuntimePool(sizeof(*Table));
    if (Table == NULL) {
        return EFI_OUT_OF_RESOURCES;
    }
    Table->Version                  = EFI_RT_PROPERTIES_TABLE_VERSION;
    Table->Length                   = sizeof(*Table);
    Table->RuntimeServicesSupported = EFI_RT_SUPPORTED_SET_VIRTUAL_ADDRESS_MAP |
                                      EFI_RT_SUPPORTED_CONVERT_POINTER |
                                      EFI_RT_SUPPORTED_RESET_SYSTEM;
    return gBS->InstallConfigurationTable(&gEfiRtPropertiesTableGuid, Table);
}
