/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Why GPU0 was refused (malisoc.h), in the System event log: as
 * woa-rk3576's rk_soc_km.h RkSocLogRefusal does for its drivers,
 * IO_ERR_CONFIGURATION_ERROR with the reason as the insertion string,
 * which Event Viewer prints under "the following information was included
 * with the event". The same text goes to the debugger. PASSIVE_LEVEL.
 *
 * Not built into the host test: only the drivers include it.
 */
#pragma once
#include <ntddk.h>
#include <ntiologc.h>

static __inline VOID MkSocLogRefusal(PVOID IoObject, NTSTATUS Status, PCWSTR Text)
{
    PIO_ERROR_LOG_PACKET packet;
    SIZE_T chars = 0, limit = ERROR_LOG_MAXIMUM_SIZE, room, size;

    while (Text[chars] != L'\0')
        chars++;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "%ws\n", Text);
    if (IoObject == NULL)
        return;
    if (limit > 255)
        limit = 255;            /* IoAllocateErrorLogEntry takes a UCHAR */
    room = (limit - sizeof(IO_ERROR_LOG_PACKET)) / sizeof(WCHAR);
    if (room < 2)
        return;
    if (chars > room - 1)
        chars = room - 1;
    size = sizeof(IO_ERROR_LOG_PACKET) + (chars + 1) * sizeof(WCHAR);
    packet = (PIO_ERROR_LOG_PACKET)IoAllocateErrorLogEntry(IoObject, (UCHAR)size);
    if (packet == NULL)
        return;
    RtlZeroMemory(packet, size);
    packet->ErrorCode = IO_ERR_CONFIGURATION_ERROR;
    packet->FinalStatus = Status;
    packet->NumberOfStrings = 1;
    packet->StringOffset = (USHORT)sizeof(IO_ERROR_LOG_PACKET);
    RtlCopyMemory((PUCHAR)packet + sizeof(IO_ERROR_LOG_PACKET), Text, chars * sizeof(WCHAR));
    IoWriteErrorLogEntry(packet);
}
