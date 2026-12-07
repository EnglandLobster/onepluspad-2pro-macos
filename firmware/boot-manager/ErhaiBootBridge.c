// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board seam for UniXNULib: consume the stage 0 handoff record, record and
// revert pre-OS boot attempt counters in the retained-memory mailbox, write
// one-shot requests, reboot to fastboot, find an embedded Darwin bundle and
// feed the watchdog while the menu waits.
//
// The mailbox page is mapped uncached in the firmware memory map (checked when
// the tree is staged), so plain 32-bit volatile accesses reach DRAM directly.
// Hardware reference: Linux sm8750-erhai.dts, pmk8550.dtsi (nvmem-reboot-mode,
// reboot-reason@48), drivers/spmi/spmi-pmic-arb.c (v7) and
// drivers/watchdog/gunyah_wdt.c.
#include <PiDxe.h>

#include "Internal.h"

#include <Library/ArmSmcLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Protocol/PartitionInfo.h>

#include "BootHandoff.h"
#include "Handoff.h"
#include "ErhaiBootBoard.h"
#include "ErhaiSdam.h"
#include "ErhaiBootTerminal.h"
#include "LinuxFdtTransplant.h"

#define DARWIN_PREV_BUNDLE_PATH L"\\EFI\\DARWIN\\BOOT.PREV.BIN"

extern EFI_GUID gSiliciumEntryArgHobGuid;

STATIC BOOLEAN              mHandoffSeen;
STATIC BOOLEAN              mHaveAndroid;
STATIC BOOLEAN              mHaveHandoffRecord;
STATIC struct stage0_record mHandoffRecord;
STATIC BOOLEAN              mHasMacosPrev;
STATIC INTN                 mConfiguredTimeout;
STATIC UINT64               mFailedMask;
STATIC BOOLEAN              mCountedCurrentEntry;

STATIC struct mailbox *GetEntryMailbox(VOID)
{
    VOID *Hob = GetFirstGuidHob(&gSiliciumEntryArgHobGuid);
    if (Hob == NULL || GET_GUID_HOB_DATA_SIZE(Hob) < sizeof(UINT64)) {
        return NULL;
    }
    return (VOID *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA(Hob);
}

STATIC struct handoff *GetEntryHandoff(VOID)
{
    struct handoff *Handoff = (struct handoff *)GetEntryMailbox();
    return (Handoff != NULL && Handoff->magic == HANDOFF_MAGIC) ? Handoff : NULL;
}

STATIC VOID MenuCheckpoint(CONST CHAR8 *Message)
{
    struct mailbox *Box = GetEntryMailbox();
    if (Box != NULL && Box->base != 0) {
        checkpoint(Box, Message);
    }
}

BOOLEAN ErhaiHasEmbeddedDarwinBundle(VOID)
{
    struct handoff *Handoff = GetEntryHandoff();
    return HANDOFF_HAS(Handoff, bundle) && Handoff->bundle != NULL;
}

EFI_HANDLE ErhaiFindPartitionByName(CONST CHAR8 *Name)
{
    if (Name == NULL || Name[0] == '\0' || AsciiStrLen(Name) > 35) {
        return NULL;
    }
    EFI_HANDLE *Handles = NULL;
    UINTN Count = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles))) {
        return NULL;
    }
    EFI_HANDLE Match = NULL;
    for (UINTN i = 0; i < Count; ++i) {
        EFI_PARTITION_INFO_PROTOCOL *Info = NULL;
        if (EFI_ERROR(gBS->HandleProtocol(Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&Info)) ||
            Info == NULL || Info->Revision < EFI_PARTITION_INFO_PROTOCOL_REVISION || Info->Type != PARTITION_TYPE_GPT) {
            continue;
        }
        UINTN k = 0;
        while (Name[k] != '\0' && k < ARRAY_SIZE(Info->Info.Gpt.PartitionName) &&
               Info->Info.Gpt.PartitionName[k] == (CHAR16)(UINT8)Name[k]) {
            ++k;
        }
        if (Name[k] == '\0' && k < ARRAY_SIZE(Info->Info.Gpt.PartitionName) && Info->Info.Gpt.PartitionName[k] == L'\0') {
            if (Match != NULL) {
                Match = NULL;
                break;
            }
            Match = Handles[i];
        }
    }
    FreePool(Handles);
    return Match;
}

EFI_STATUS ErhaiTransplantLinuxFdt(VOID *Tree)
{
    struct handoff *Handoff = GetEntryHandoff();
    if (!HANDOFF_HAS(Handoff, fdt) || Handoff->fdt == NULL || lfdt_check_header(Handoff->fdt) != 0) {
        MenuCheckpoint("Menu linux FDT missing in handoff\n");
        return EFI_SUCCESS;
    }
    if (linux_fdt_transplant(Handoff->fdt, Tree) != 0) {
        MenuCheckpoint("Menu linux FDT transplant failed\n");
        return EFI_VOLUME_CORRUPTED;
    }
    MenuCheckpoint("Menu linux FDT transplanted\n");
    return EFI_SUCCESS;
}

EFI_STATUS ErhaiLoadEntryArgs(
    EFI_HANDLE Volume, CONST CHAR16 *ArgsFile, CONST CHAR16 *ExtraArgs, CHAR16 **OutOptions)
{
    VOID *Raw = NULL;
    UINTN Size = 0;
    EFI_STATUS Status = UniXNUReadFile(Volume, ArgsFile, &Raw, &Size);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    CHAR8 *Text = Raw;
    UINTN Start = 0;
    while (Start < Size && (Text[Start] == ' ' || Text[Start] == '\t' || Text[Start] == '\r' || Text[Start] == '\n')) {
        ++Start;
    }
    while (Size > Start && (Text[Size - 1] == ' ' || Text[Size - 1] == '\t' || Text[Size - 1] == '\r' ||
                            Text[Size - 1] == '\n' || Text[Size - 1] == '\0')) {
        --Size;
    }
    UINTN BaseLen = Size - Start;
    UINTN ExtraLen = (ExtraArgs != NULL) ? StrLen(ExtraArgs) : 0;
    CHAR16 *Combined = AllocateZeroPool((BaseLen + (BaseLen && ExtraLen ? 1 : 0) + ExtraLen + 1) * sizeof(CHAR16));
    if (Combined == NULL) {
        FreePool(Raw);
        return EFI_OUT_OF_RESOURCES;
    }
    UINTN Out = 0;
    for (UINTN i = 0; i < BaseLen; ++i) {
        UINT8 ch = (UINT8)Text[Start + i];
        Combined[Out++] = (ch >= 0x20U && ch < 0x7FU) ? (CHAR16)ch : L' ';
    }
    FreePool(Raw);
    if (ExtraLen > 0) {
        if (Out > 0) Combined[Out++] = L' ';
        CopyMem(Combined + Out, ExtraArgs, ExtraLen * sizeof(CHAR16));
        Out += ExtraLen;
    }
    Combined[Out] = L'\0';
    *OutOptions = Combined;
    return EFI_SUCCESS;
}

VOID ErhaiMenuWatchdogKick(VOID)
{
    // Gunyah watchdog PING (SMC32 0x86000007, Linux drivers/watchdog/gunyah_wdt.c).
    ARM_SMC_ARGS Args;
    ZeroMem(&Args, sizeof(Args));
    Args.Arg0 = 0x86000007U;
    ArmCallSmc(&Args);
}

VOID ErhaiMenuNoteHealthyExit(VOID)
{
    struct stage0_sdam_io Sdam;
    UINT16                Apid = 0;
    if (!EFI_ERROR(ErhaiSdamInit(&Sdam, &Apid))) {
        (VOID)stage0_sdam_guard_clear_launcher(&Sdam);
    }
}

VOID ErhaiBeforeStartEntry(CONST CHAR8 *EntryId)
{
    struct stage0_sdam_io Sdam;
    UINT16                Apid = 0;
    if (EFI_ERROR(ErhaiSdamInit(&Sdam, &Apid))) {
        return;
    }
    if (EntryId != NULL && AsciiStrCmp(EntryId, "linux") == 0) {
        if (!mCountedCurrentEntry && stage0_sdam_guard_note_linux(&Sdam) != 0U) {
            mCountedCurrentEntry = TRUE;
        }
    } else {
        (VOID)stage0_sdam_guard_clear_launcher(&Sdam);
    }
}

VOID ErhaiAfterEntryReturned(CONST CHAR8 *EntryId)
{
    struct stage0_sdam_io Sdam;
    struct stage0_guard   Guard;
    UINT16                Apid = 0;
    if (!EFI_ERROR(ErhaiSdamInit(&Sdam, &Apid))) {
        (VOID)boot_record_entry_failure(&Sdam, EntryId, mCountedCurrentEntry ? 1 : 0);
        if (stage0_sdam_guard_read(&Sdam, &Guard) != 0 || mHaveHandoffRecord) {
            mHandoffRecord.attempts[STAGE0_ATTEMPT_BOOT_BIN] = Guard.boot_bin;
            mHandoffRecord.attempts[STAGE0_ID_MACOS]         = Guard.macos;
            mHandoffRecord.attempts[STAGE0_ID_LINUX]         = Guard.linux_os;
            mHaveHandoffRecord                               = TRUE;
        }
    }
    mCountedCurrentEntry = FALSE;
}

VOID ErhaiHandleEntryFailed(
    CONST UNIXNU_CONFIG *Config,
    UINTN FailedIndex,
    CONST UNIXNU_ENTRY *Entry)
{
    if (FailedIndex < 64) {
        mFailedMask |= (1ULL << FailedIndex);
    }
    CONST CHAR8 *EntryId   = (Entry != NULL) ? Entry->Id : NULL;
    BOOLEAN      IsAction  = (Entry != NULL && Entry->Type == UniXNUEntryAction);
    BOOLEAN      WasPaused = mHaveHandoffRecord &&
                             boot_entry_should_pause(EntryId, &mHandoffRecord, mHasMacosPrev ? 1 : 0) != 0;

    ErhaiAfterEntryReturned(EntryId);

    if (Config != NULL &&
        boot_decide_after_failure(EntryId, (unsigned)FailedIndex, (unsigned)Config->DefaultIndex,
                                  IsAction ? 1 : 0, WasPaused ? 1 : 0) == BOOT_FAIL_COLD_RESET) {
        MenuCheckpoint("Menu default entry failed; cold reset\n");
        gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    }
}

BOOLEAN ErhaiSelectAutoTarget(CONST UNIXNU_CONFIG *Config, OUT UINTN *OutIndex)
{
    if (Config == NULL || Config->EntryCount == 0 || OutIndex == NULL) {
        return FALSE;
    }
    CONST CHAR8 **Ids = AllocateZeroPool(Config->EntryCount * sizeof(CHAR8 *));
    if (Ids == NULL) {
        return FALSE;
    }
    for (UINTN i = 0; i < Config->EntryCount; ++i) {
        Ids[i] = Config->Entries[i].Id;
    }
    struct boot_auto_target Target = boot_select_auto_target(
        Ids, (unsigned)Config->EntryCount, (unsigned)Config->DefaultIndex,
        mFailedMask, mHaveHandoffRecord ? &mHandoffRecord : NULL, mHasMacosPrev ? 1 : 0);
    FreePool(Ids);

    if (Target.kind == BOOT_AUTO_ENTRY) {
        *OutIndex = (UINTN)Target.entry_index;
        return TRUE;
    }
    return FALSE;
}

UINTN ErhaiGetResumeCountdownSec(CONST UNIXNU_CONFIG *Config)
{
    (VOID)Config;
    return (mConfiguredTimeout > 0) ? (UINTN)mConfiguredTimeout : 0;
}

VOID ErhaiEnterTerminal(VOID)
{
    ErhaiEnterTerminalState(GetEntryMailbox(), "Menu");
}

EFI_STATUS ErhaiBootActionAndroid(VOID)
{
    if (mHandoffSeen && !mHaveAndroid) {
        MenuCheckpoint("Menu android unavailable: no Android kernel\n");
        return EFI_NOT_FOUND;
    }
    struct stage0_sdam_io Sdam;
    UINT16                Apid = 0;
    EFI_STATUS            Status = ErhaiSdamInit(&Sdam, &Apid);
    if (EFI_ERROR(Status)) {
        MenuCheckpoint("Menu android unavailable: no SDAM2\n");
        return EFI_UNSUPPORTED;
    }
    // Only stage 0 clears the one-shot request before jumping to Android.
    if (stage0_sdam_request_write(&Sdam, STAGE0_ID_ANDROID) != 0) {
        MenuCheckpoint("Menu android failed: SDAM2 read-back\n");
        return EFI_DEVICE_ERROR;
    }
    (VOID)stage0_sdam_guard_clear_launcher(&Sdam);
    MenuCheckpoint("Menu android request written\n");
    gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    return EFI_DEVICE_ERROR;
}

EFI_STATUS ErhaiBootActionFastboot(VOID)
{
    return ErhaiEnterFastboot(GetEntryMailbox(), "Menu");
}

// Drop entries that cannot work on this installation: without an Android
// kernel in boot_a the request would only come back to this menu.
STATIC VOID DropAndroidEntries(UNIXNU_CONFIG *Config)
{
    UINTN Out = 0;
    UINTN Default = Config->DefaultIndex;
    for (UINTN In = 0; In < Config->EntryCount; ++In) {
        UNIXNU_ENTRY *Entry = &Config->Entries[In];
        if (Entry->Type == UniXNUEntryAction && Entry->Action == UniXNUActionAndroid && Config->EntryCount - (In - Out) > 1) {
            if (In < Config->DefaultIndex) {
                --Default;
            } else if (In == Config->DefaultIndex) {
                Default = 0;
            }
            continue;
        }
        if (Out != In) {
            CopyMem(&Config->Entries[Out], Entry, sizeof(*Entry));
        }
        ++Out;
    }
    Config->EntryCount   = Out;
    Config->DefaultIndex = Default < Out ? Default : 0;
}

STATIC BOOLEAN HasMacosFallbackBundle(CONST UNIXNU_CONFIG *Config)
{
    for (UINTN i = 0; i < Config->EntryCount; ++i) {
        CONST UNIXNU_ENTRY *Entry = &Config->Entries[i];
        if (Entry->Id != NULL && AsciiStrCmp(Entry->Id, "macos") == 0 && Entry->Volume != NULL) {
            return UniXNUFileExists(Entry->Volume, DARWIN_PREV_BUNDLE_PATH);
        }
    }
    return FALSE;
}

VOID ErhaiApplyStage0Handoff(UNIXNU_CONFIG *Config)
{
    if (Config == NULL || Config->EntryCount == 0) {
        return;
    }

    mConfiguredTimeout   = Config->Timeout;
    mFailedMask          = 0;
    mCountedCurrentEntry = FALSE;
    mHaveHandoffRecord   = FALSE;
    stage0_record_zero(&mHandoffRecord);

    struct stage0_record  Handoff;
    struct stage0_sdam_io Sdam;
    struct stage0_guard   Guard;
    UINT16                SdamApid = 0;
    BOOLEAN               HaveSdam = !EFI_ERROR(ErhaiSdamInit(&Sdam, &SdamApid));
    if (HaveSdam) {
        (VOID)stage0_sdam_stage_write(&Sdam, (stage0_u8)ERHAI_SDAM_STAGE_OFFSET, STAGE0_BOOT_STAGE_UEFI);
    }
    volatile void        *Mailbox  = ERHAI_MAILBOX_BASE != 0 ? (volatile void *)(UINTN)ERHAI_MAILBOX_BASE : NULL;
    if (Mailbox != NULL && stage0_handoff_consume(Mailbox, &Handoff)) {
        mHandoffSeen = TRUE;
        mHaveAndroid = (Handoff.flags & STAGE0_HF_HAVE_ANDROID) != 0;

        CHAR8 Line[144];
        AsciiSPrint(Line, sizeof(Line),
                    "Menu handoff target=%u request=%u keys=%02x flags=%02x mode=%u attempts=%u/%u/%u/%u\n",
                    Handoff.target, Handoff.request_target, Handoff.keys, Handoff.flags, Handoff.boot_mode,
                    Handoff.attempts[0], Handoff.attempts[1], Handoff.attempts[2], Handoff.attempts[3]);
        MenuCheckpoint(Line);

        if (!mHaveAndroid) {
            DropAndroidEntries(Config);
        }
    } else if (HaveSdam && stage0_sdam_guard_read(&Sdam, &Guard)) {
        // Temporary RAM boots enter UEFI without Stage 0; still honor active guard counts.
        stage0_record_zero(&Handoff);
        Handoff.attempts[STAGE0_ATTEMPT_BOOT_BIN] = Guard.boot_bin;
        Handoff.attempts[STAGE0_ID_MACOS]         = Guard.macos;
        Handoff.attempts[STAGE0_ID_LINUX]         = Guard.linux_os;
        MenuCheckpoint("Menu handoff absent; guard record active\n");
    } else {
        mHasMacosPrev = HasMacosFallbackBundle(Config);
        MenuCheckpoint("Menu handoff absent\n");
        return;
    }

    mHasMacosPrev      = HasMacosFallbackBundle(Config);
    mHandoffRecord     = Handoff;
    mHaveHandoffRecord = TRUE;

    CONST CHAR8 **Ids = AllocateZeroPool(Config->EntryCount * sizeof(CHAR8 *));
    if (Ids == NULL) {
        return;
    }
    for (UINTN i = 0; i < Config->EntryCount; ++i) {
        Ids[i] = Config->Entries[i].Id;
    }
    struct boot_menu_decision Decision = boot_apply_handoff_policy_ex(
        Ids, (unsigned)Config->EntryCount, (unsigned)Config->DefaultIndex,
        (int)Config->Timeout, &Handoff, mHasMacosPrev ? 1 : 0);
    FreePool(Ids);

    Config->DefaultIndex = Decision.default_index;
    Config->Timeout      = (INTN)Decision.menu_countdown_sec;
    if (Decision.notice != NULL) {
        AsciiStrCpyS(Config->Notice, sizeof(Config->Notice), Decision.notice);
    }
}
