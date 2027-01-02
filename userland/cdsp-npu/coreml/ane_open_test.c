// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MuyuAneProgram.h"
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>

static int check(const char *name, unsigned type, int starting) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
    if (!service) return 1;
    io_connect_t conn = 0;
    kern_return_t rc = IOServiceOpen(service, mach_task_self(), type, &conn);
    IOObjectRelease(service);
    if (rc) return 2;
    unsigned char info[MuyuAneOpenBytes] = {0}, result[MuyuAneOpenBytes] = {0};
    memset(info + 24, 0xff, 4);
    unsigned char expected[sizeof(info)];
    memcpy(expected, info, sizeof(info));
    expected[MuyuAneOpenStatusOffset] = 1;
    size_t size = sizeof(result);
    rc = IOConnectCallStructMethod(conn, MuyuAneOpen, info, sizeof(info) - 1, result, &size);
    if (rc != kIOReturnBadArgument) return 3;
    MuyuAneCreateRequest request = {(uintptr_t)info, sizeof(info), (uintptr_t)result, sizeof(result)};
    if (type == MuyuAneController &&
        IOConnectCallStructMethod(conn, MuyuAneProgramCreate, &request, sizeof(request), NULL, NULL)
            != kIOReturnNotOpen)
        return 8;
    for (int i = 0; i < 2; i++) {
        size = sizeof(result);
        rc = IOConnectCallStructMethod(conn, MuyuAneOpen, info, sizeof(info), result, &size);
        if (starting && type != MuyuAneController) {
            IOServiceClose(conn);
            return rc == kIOReturnNotReady ? 0 : 23;
        }
        if (rc || size != sizeof(result) || memcmp(expected, result, size)) return 4;
        rc = IOConnectCallStructMethod(conn, MuyuAneOpen, info, sizeof(info), result, &size);
        if (rc != kIOReturnExclusiveAccess) return 5;
        if (starting) {
            if (IOConnectCallStructMethod(conn, MuyuAneProgramCreate, &request, sizeof(request), NULL, NULL)
                != kIOReturnNotReady)
                return 24;
        } else if (type == MuyuAneController) {
            request.output = request.input;
            if (IOConnectCallStructMethod(conn, MuyuAneProgramCreate, &request, sizeof(request), NULL, NULL)
                != kIOReturnBadArgument)
                return 9;
            request.output = (uintptr_t)result;
            if (IOConnectCallStructMethod(conn, MuyuAneProgramCreate, &request, sizeof(request), NULL, NULL)
                != kIOReturnUnsupported)
                return 10;
        }
        if (IOConnectCallScalarMethod(conn, MuyuAneClose, NULL, 0, NULL, NULL)) return 6;
        if (IOConnectCallScalarMethod(conn, MuyuAneClose, NULL, 0, NULL, NULL) != kIOReturnNotOpen)
            return 7;
    }
    IOServiceClose(conn);
    return 0;
}

// Exercise only the experimental Muyu user client. No DSP workload is submitted.
static int checkProgram(void) {
    io_service_t root = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ANEDriver"));
    if (!root) return 11;
    io_connect_t worker = 0, client = 0;
    if (IOServiceOpen(root, mach_task_self(), MuyuAneWorker, &worker) ||
        IOServiceOpen(root, mach_task_self(), MuyuAneController, &client)) return 12;
    IOObjectRelease(root);
    MuyuAneRegistration model = {.program = 42, .inputChannels = 64, .outputChannels = 10};
    memset(model.key, 'A', sizeof(model.key));
    if (IOConnectCallStructMethod(worker, MuyuAneRegisterModel, &model, sizeof(model), NULL, NULL))
        return 13;
    unsigned char info[MuyuAneOpenBytes] = {0}, result[MuyuAneOpenBytes] = {0};
    size_t size = sizeof(result);
    if (IOConnectCallStructMethod(client, MuyuAneOpen, info, sizeof(info), result, &size)) return 14;
    unsigned char input[MuyuAneCreateBytes] = {0};
    snprintf((char *)input + MuyuAneCreatePath, sizeof(input) - MuyuAneCreatePath,
             "/Library/Caches/com.apple.aned/test/ModelAssetsCache/fixture/%.64s/%.64s/model.hwx",
             model.key, model.key);
    MuyuAneCreateInfo reply = {0};
    MuyuAneCreateRequest req = {(uintptr_t)input, sizeof(input), (uintptr_t)&reply, sizeof(reply)};
    if (IOConnectCallStructMethod(client, MuyuAneProgramCreate, &req, sizeof(req), NULL, NULL) ||
        reply.program != model.program || reply.inputs != 1 || reply.outputs != 1 || reply.procedures != 1)
        return 15;
    MuyuAneProgramTable table = {0};
    reply.table = (uintptr_t)&table;
    reply.tableBytes = sizeof(table) - 1;
    if (IOConnectCallStructMethod(client, MuyuAnePopulate, &req, sizeof(req), NULL, NULL) !=
        kIOReturnBadArgument) return 16;
    reply.tableBytes++;
    if (IOConnectCallStructMethod(client, MuyuAnePopulate, &req, sizeof(req), NULL, NULL) ||
        table.input.bytes != 4096 || table.output.bytes != 640 || table.procedure.inputs != 1 ||
        table.procedure.outputs != 1) return 17;
    MuyuAnePrepareInfo prepare = {.program = model.program + 1}, prepared = {0};
    size = sizeof(prepared);
    if (IOConnectCallStructMethod(client, MuyuAnePrepare, &prepare, sizeof(prepare), &prepared, &size)
        != kIOReturnNotFound) return 18;
    prepare.program = model.program;
    size = sizeof(prepared);
    if (IOConnectCallStructMethod(client, MuyuAnePrepare, &prepare, sizeof(prepare), &prepared, &size) ||
        prepared.program != model.program || prepared.intermediate) return 19;
    uint64_t destroy[2] = {model.program, 0};
    if (IOConnectCallStructMethod(client, MuyuAneDestroy, destroy, sizeof(destroy), NULL, NULL)) return 20;
    if (IOConnectCallStructMethod(client, MuyuAneDestroy, destroy, sizeof(destroy), NULL, NULL) !=
        kIOReturnNotFound) return 21;
    IOServiceClose(worker);
    if (IOConnectCallStructMethod(client, MuyuAneProgramCreate, &req, sizeof(req), NULL, NULL) !=
        kIOReturnUnsupported) return 22;
    IOServiceClose(client);
    return 0;
}

int main(int argc, char **argv) {
    int starting = argc == 2 && !strcmp(argv[1], "--starting");
    if (argc != 1 && !starting) return 64;
    const char *services[] = {"ANEDriver", "H11ANEIn"};
    for (unsigned i = 0; i < 2; i++) {
        int status = check(services[i], i ? 0 : MuyuAneController, starting);
        printf("%s open/close test rc=%d\n", services[i], status);
        if (status) return status;
    }
    if (starting) return 0;
    int status = checkProgram();
    printf("ANEDriver program lifecycle rc=%d\n", status);
    return status;
}
