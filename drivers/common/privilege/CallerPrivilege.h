// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: erhai @ 190aa67, drivers/common/privilege/CallerPrivilege.h
// Who is calling a driver interface, as IOUserClient::clientHasPrivilege sees the task, for settings that belong to
// root or to the user at the console. Pass the calling task; in setProperties that is current_task(), because
// is_io_registry_entry_set_properties calls it in the caller's thread (iokit/Kernel/IOUserClient.cpp:4181-4268).
//
// What the two privileges check in XNU (xnu-12377.121.6):
// - kIOClientPrivilegeAdministrator is "root" (iokit/IOKit/IOUserClient.h:107): the effective UID of the task's
//   security token is 0 (iokit/Kernel/IOUserClient.cpp:1500-1508; the token's first word is kauth_cred_getuid,
//   bsd/kern/kern_prot.c:1682). Membership of the admin group does not count.
// - "console" (kIOClientPrivilegeConsoleUser, iokit/IOKit/IOKitKeysPrivate.h:65): the token's UID is a user listed
//   in the registry root's IOConsoleUsers with kCGSSessionOnConsoleKey true (iokit/Kernel/IOUserClient.cpp:1517-1532,
//   CopyConsoleUser 1380-1401). Root is not listed there, so it is asked for first.
#pragma once
#include <IOKit/IOUserClient.h>

enum class CallerPrivilege { None, Console, Root };

inline CallerPrivilege callerPrivilege(task_t task) {
    if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess)
        return CallerPrivilege::Root;
    if (IOUserClient::clientHasPrivilege(task, "console") == kIOReturnSuccess) return CallerPrivilege::Console;
    return CallerPrivilege::None;
}
