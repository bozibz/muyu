/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * The boot guard slots (boot/guard/boot_guard.h) on the macos_nvram block
 * device the UFS driver publishes (firmware/ufs-loader/EspVolume.c), for
 * UniXNULaunchDxe, UniXNULib (ErhaiBootBridge.c) and DarwinLoader. Every write
 * is forced unit access.
 *
 * Requires boot_guard.h, BaseMemoryLib, MemoryAllocationLib, UefiBootServicesTableLib,
 * Protocol/BlockIo.h and Protocol/PartitionInfo.h to be included beforehand.
 */
#ifndef ERHAI_GUARD_STORE_H
#define ERHAI_GUARD_STORE_H

STATIC UINT8 mErhaiGuardSlot[BOOT_GUARD_SLOT_BYTES];

STATIC BOOLEAN
ErhaiGuardIsPartition(CONST EFI_PARTITION_INFO_PROTOCOL *Info)
{
    STATIC CONST UINT8 Type[16] = BOOT_GUARD_PART_TYPE_GPT;
    STATIC CONST CHAR8 Name[]   = BOOT_GUARD_PART_NAME;
    if (Info == NULL || Info->Revision < EFI_PARTITION_INFO_PROTOCOL_REVISION ||
        Info->Type != PARTITION_TYPE_GPT ||
        CompareMem(&Info->Info.Gpt.PartitionTypeGUID, Type, sizeof(Type)) != 0) {
        return FALSE;
    }
    UINTN i = 0;
    while (Name[i] != '\0' && i < ARRAY_SIZE(Info->Info.Gpt.PartitionName) &&
           Info->Info.Gpt.PartitionName[i] == (CHAR16)Name[i]) {
        ++i;
    }
    return Name[i] == '\0' &&
           (i == ARRAY_SIZE(Info->Info.Gpt.PartitionName) || Info->Info.Gpt.PartitionName[i] == L'\0');
}

STATIC EFI_STATUS
ErhaiGuardTransfer(EFI_BLOCK_IO_PROTOCOL *Block, unsigned Slot, BOOLEAN Write)
{
    if (Block == NULL || Block->Media == NULL || Block->Media->BlockSize == 0 ||
        Slot >= BOOT_GUARD_SLOTS ||
        (Write ? Block->WriteBlocks == NULL : Block->ReadBlocks == NULL)) {
        return EFI_INVALID_PARAMETER;
    }
    EFI_LBA Lba = ((EFI_LBA)Slot * BOOT_GUARD_SLOT_BYTES) / Block->Media->BlockSize;
    return Write ? Block->WriteBlocks(Block, Block->Media->MediaId, Lba, sizeof(mErhaiGuardSlot), mErhaiGuardSlot)
                 : Block->ReadBlocks(Block, Block->Media->MediaId, Lba, sizeof(mErhaiGuardSlot), mErhaiGuardSlot);
}

STATIC int
ErhaiGuardRead(VOID *Ctx, unsigned Slot, boot_guard_u8 Record[BOOT_GUARD_RECORD_BYTES])
{
    if (Ctx == NULL || Record == NULL || EFI_ERROR(ErhaiGuardTransfer(Ctx, Slot, FALSE))) {
        return -1;
    }
    CopyMem(Record, mErhaiGuardSlot, BOOT_GUARD_RECORD_BYTES);
    return 0;
}

STATIC int
ErhaiGuardWrite(VOID *Ctx, unsigned Slot, CONST boot_guard_u8 Record[BOOT_GUARD_RECORD_BYTES])
{
    if (Ctx == NULL || Record == NULL) {
        return -1;
    }
    ZeroMem(mErhaiGuardSlot, sizeof(mErhaiGuardSlot));
    CopyMem(mErhaiGuardSlot, Record, BOOT_GUARD_RECORD_BYTES);
    return EFI_ERROR(ErhaiGuardTransfer(Ctx, Slot, TRUE)) ? -1 : 0;
}

/* Finds the writable macos_nvram block device by GPT type and name; EFI_NOT_FOUND without one. */
STATIC EFI_STATUS
ErhaiGuardInit(struct boot_guard_io *Io)
{
    EFI_HANDLE *Handles = NULL;
    UINTN       Count   = 0;
    if (Io == NULL ||
        EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles))) {
        return EFI_NOT_FOUND;
    }
    EFI_BLOCK_IO_PROTOCOL *Found = NULL;
    for (UINTN i = 0; i < Count && Found == NULL; ++i) {
        EFI_PARTITION_INFO_PROTOCOL *Info  = NULL;
        EFI_BLOCK_IO_PROTOCOL       *Block = NULL;
        if (EFI_ERROR(gBS->HandleProtocol(Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&Info)) ||
            Info == NULL || !ErhaiGuardIsPartition(Info) ||
            EFI_ERROR(gBS->HandleProtocol(Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&Block)) ||
            Block == NULL || Block->Media == NULL ||
            Block->ReadBlocks == NULL || Block->WriteBlocks == NULL) {
            continue;
        }
        UINT32 Bytes = Block->Media->BlockSize;
        if (!Block->Media->ReadOnly && Bytes != 0 && BOOT_GUARD_SLOT_BYTES % Bytes == 0 &&
            Block->Media->LastBlock >= (BOOT_GUARD_SLOTS * BOOT_GUARD_SLOT_BYTES) / Bytes - 1) {
            Found = Block;
        }
    }
    if (Handles != NULL) {
        FreePool(Handles);
    }
    if (Found == NULL) {
        return EFI_NOT_FOUND;
    }
    Io->read  = ErhaiGuardRead;
    Io->write = ErhaiGuardWrite;
    Io->ctx   = Found;
    return EFI_SUCCESS;
}

#endif /* ERHAI_GUARD_STORE_H */
