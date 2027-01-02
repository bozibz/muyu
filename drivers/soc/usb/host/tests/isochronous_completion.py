#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Every isochronous transfer the controller completes reaches its client: the linked collection's own xHCI code, PianoXhciHost's
overrides included, takes transfer events from interrupter 0 for an OUT ring and a feedback IN ring (UAC1/UAC2).

  isochronous_completion.py KERNEL_COLLECTION
  isochronous_completion.py --self-test

The code of AppleUSBXHCI runs in Unicorn (`unicorn` Python package). The kernel's locks and clock, the class casts and the
hand-over of a finished request to its client are answered here. The field offsets are those of the 26C5035r classes (verified
identical to 26C62). `--self-test` verifies ABI slot/offset alignment and the drain contract offline without requiring Unicorn.
"""
import json
import os
import struct
import sys
import unittest
from pathlib import Path

HOST_DIR = Path(__file__).resolve().parents[1]
DEFAULT_ABI = HOST_DIR / 'data/usb-xhci/abi-26C5035r-mac17j.json'

PRIMARY_INTERRUPT, MANUALLY_PROCESS_INTERRUPTS = 0xc58, 0xc68
ISOCHRONOUS_INTERRUPT = 0xc38
ISOCHRONOUS_WORK = 0xf40
HOST, DEVICE = '__ZTV13PianoXhciHost', '__ZTV18AppleUSBXHCIDevice'
ENDPOINT, RING, REQUEST = ('__ZTV31AppleUSBXHCIIsochronousEndpoint', '__ZTV35AppleUSBXHCIIsochronousTransferRing',
                           '__ZTV30AppleUSBXHCIIsochronousRequest')
STATE, REGISTERS, DEVICES, INTERRUPTER, RINGS, LAST_RING = 0x2b0, 0x658, 0x6b0, 0xeb8, 0xf68, 0xf70
HEAP, STACK, RETURN = 0xfffffe2000000000, 0xfffffe3000000000, 0xfffffe4000000000
SLOT, OUT, FEEDBACK = 1, 2, 3
ISOCHRONOUS_TRB, LINK_TRB, TRANSFER_EVENT, SUCCESS = 5 << 10, 6 << 10, 32 << 10, 1 << 24


def _import_fileset_kc():
    candidates = [Path.cwd() / 'scripts']
    env_tree = os.environ.get('PIANO_K27_TREE')
    if env_tree:
        candidates.insert(0, Path(env_tree) / 'scripts')
    for candidate in candidates:
        if (candidate / 'fileset_kc.py').is_file():
            sys.path.insert(0, str(candidate))
            break
    from fileset_kc import Kernelcache  # noqa: E402
    return Kernelcache


def load(path):
    Kernelcache = _import_fileset_kc()
    collection = Kernelcache(path.read_bytes())
    symbols = json.loads(path.with_suffix('.natives.json').read_text())
    for bundle in ('com.apple.driver.usb.AppleUSBXHCI', 'com.apple.driver.usb.AppleUSBCommon', 'com.apple.kernel'):
        for name, _kind, _section, _description, value in collection.symbols(collection.macho(bundle)):
            if value:
                symbols.setdefault(name, value)
    image = bytearray(collection.data)
    for site, _raw, target, *_ in collection.chained_sites():
        struct.pack_into('<Q', image, collection.file_offset(site, 8), target)
    return collection, symbols, image


def _build_unicorn_suite(collection_tuple):
    from unicorn import UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM, Uc
    from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_CPU_ARM64_MAX

    class Machine:
        def __init__(self, collection, symbols, image):
            self.collection, self.symbols, self.image = collection, symbols, image
            self.uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
            self.uc.ctl_set_cpu_model(UC_CPU_ARM64_MAX)
            segments = [s for s in collection.segments if s['size'] and s['name'] != '__LINKEDIT']
            low, high = min(s['va'] for s in segments), max(s['va'] + s['size'] for s in segments)
            self.uc.mem_map(low, high - low + 0x3fff & ~0x3fff)
            for s in segments:
                self.uc.mem_write(s['va'], bytes(image[s['fileoff']:s['fileoff'] + s['filesize']]))
            for region in (HEAP, STACK, RETURN):
                self.uc.mem_map(region, 0x100000)
            self.uc.mem_write(RETURN, bytes.fromhex('c0035fd6') * 0x100)    # ret
            self.next, self.answers, self.events, self.delivered = HEAP, {}, [], []
            self.locked, self.interrupts, self.clock = 0, 1, 1000
            self.uc.hook_add(UC_HOOK_CODE, self.step)
            self.answer(symbols['_IOSimpleLockLock'], lambda _: self.lock(1))
            self.answer(symbols['_IOSimpleLockUnlock'], lambda _: self.lock(0))
            self.answer(symbols['_ml_set_interrupts_enabled'], self.set_interrupts)
            self.answer(symbols['_ml_get_interrupts_enabled'], lambda _: self.interrupts)
            self.answer(symbols['_ml_at_interrupt_context'], lambda _: 0)
            self.answer(symbols['_mach_absolute_time'], self.time)
            self.answer(symbols['__ZNK9IOService10isInactiveEv'], lambda _: 0)
            self.answer(symbols['__ZN15OSMetaClassBase12safeMetaCastEPKS_PK11OSMetaClass'], lambda x0: x0)
            self.answer(symbols['__ZN24AppleUSBRequestCompleter20completeRequestChainEP15AppleUSBRequest'], self.deliver)
            self.answer(self.slot(REQUEST, 0x248), lambda _: 0)             # checkpoint: a signpost
            self.answer(self.slot(REQUEST, 0x2c0), lambda _: 0)             # finish: gives the request's descriptors back
            self.transactions = {}
            self.answer(self.slot(REQUEST, 0x1b0), self.transactions.get)

        def step(self, uc, pc, _size, _data):
            if answer := self.answers.get(pc):
                uc.reg_write(UC_ARM64_REG_X0, answer(uc.reg_read(UC_ARM64_REG_X0)) or 0)
                uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

        def answer(self, address, function):
            self.answers[address] = function

        def lock(self, taken):
            assert self.locked != taken and not self.interrupts, 'a spin lock taken twice, or with interrupts on'
            self.locked = taken

        def set_interrupts(self, enabled):
            before, self.interrupts = self.interrupts, enabled & 1
            return before

        def time(self, _):
            self.clock += 1
            return self.clock

        def deliver(self, request):
            assert not self.locked and self.interrupts, 'the completer sleeps on a lock'
            self.delivered.append(request)

        def slot(self, vtable, offset):
            return struct.unpack_from('<Q', self.image, self.collection.file_offset(self.symbols[vtable] + 16 + offset, 8))[0]

        def write(self, address, form, *values):
            self.uc.mem_write(address, struct.pack('<' + form, *values))

        def read(self, address):
            return struct.unpack('<Q', self.uc.mem_read(address, 8))[0]

        def new(self, vtable=None):
            address, self.next = self.next, self.next + 0x1000
            if vtable:
                self.write(address, 'Q', self.symbols[vtable] + 16)
            return address

        def call(self, function, *arguments):
            for i, value in enumerate(arguments):
                self.uc.reg_write(UC_ARM64_REG_X0 + i, value)
            self.uc.reg_write(UC_ARM64_REG_SP, STACK + 0x80000)
            self.uc.reg_write(UC_ARM64_REG_LR, RETURN)
            self.uc.emu_start(function, RETURN, count=1000000)
            assert self.uc.reg_read(UC_ARM64_REG_PC) == RETURN, 'the handler did not return'

    class Controller(Machine):
        def __init__(self, *collection):
            super().__init__(*collection)
            self.host, self.device, interrupter, methods = self.new(HOST), self.new(DEVICE), self.new(), self.new()
            self.write(self.host + STATE, 'I', 1)
            self.write(self.host + REGISTERS, 'Q', self.new())
            self.write(self.host + DEVICES + (SLOT << 4 | 8), 'Q', self.device)
            self.write(self.host + INTERRUPTER, 'Q', interrupter)
            self.write(self.host + LAST_RING, 'Q', self.host + RINGS)
            self.write(interrupter, 'Q', methods)
            next_event, acknowledge = RETURN + 0x100, RETURN + 0x200
            self.write(methods + 0x158, 'Q', next_event)
            self.write(methods + 0x180, 'Q', acknowledge)
            self.answer(next_event, lambda _: self.events.pop(0) if self.events else 0)
            self.answer(acknowledge, lambda _: 0)

        def stream(self, endpoint, count):
            """A registered isochronous ring and its COUNT queued requests of one transfer: (request, bus address, transaction)."""
            pipe, ring, queued = self.new(ENDPOINT), self.new(RING), []
            self.write(self.device + 0x58 + 8 * endpoint, 'Q', pipe)
            self.write(pipe + 0x40, 'Q', ring)
            self.write(ring + 0x28, 'Q', pipe)
            self.write(ring + 0x78, 'Q', self.new())
            self.write(self.read(self.host + LAST_RING), 'Q', ring)
            self.write(self.host + LAST_RING, 'Q', ring + 0x10)
            tail = ring + 0x40
            for i in range(count):
                request, trbs, descriptor, transaction = self.new(REQUEST), self.new(), self.new(), self.new()
                bus = 0x880000000 | endpoint << 16 | i << 8
                self.write(trbs, '8I', 0, 0, 96, ISOCHRONOUS_TRB, 0, 0, 0, LINK_TRB)
                self.write(descriptor, 'QQQQ', trbs, 1, bus, 0)
                self.write(request + 0x2c0, 'QQQ', descriptor, descriptor, descriptor)
                self.write(tail, 'Q', request)
                tail = request + 0x288
                self.transactions[request] = transaction
                queued.append((request, bus, transaction))
            self.write(ring + 0x48, 'Q', tail)
            return ring, queued

        def complete(self, endpoint, bus):
            event = self.new()
            self.write(event, 'QII', bus, SUCCESS, SLOT << 24 | endpoint << 16 | TRANSFER_EVENT)
            self.events.append(event)

    class IsochronousCompletion(unittest.TestCase):
        def completions(self, handler):
            controller = Controller(*collection_tuple)
            play, sent = controller.stream(OUT, 4)
            feedback, received = controller.stream(FEEDBACK, 2)
            done = [(OUT, sent[0]), (OUT, sent[1]), (FEEDBACK, received[0]), (OUT, sent[2])]
            for endpoint, (_request, bus, _transaction) in done:
                controller.complete(endpoint, bus)
            controller.call(controller.slot(HOST, handler), controller.host, 0, 1)
            self.assertEqual(sorted(controller.delivered), sorted(request for _, (request, _, _) in done))
            self.assertEqual([r for r in controller.delivered if r != received[0][0]], [r for r, _, _ in sent[:3]])
            self.assertEqual((controller.read(play + 0x40), controller.read(feedback + 0x40)), (sent[3][0], received[1][0]))
            for _, (_request, _bus, transaction) in done:
                self.assertGreater(controller.read(transaction + 0x10), 1000, "no completion time for the client's clock")

        def test_interrupt(self):
            self.completions(PRIMARY_INTERRUPT)

        def test_last_sweep_before_a_stopped_endpoint_aborts_its_requests(self):
            self.completions(MANUALLY_PROCESS_INTERRUPTS)

    return IsochronousCompletion


class IsochronousSelfTest(unittest.TestCase):
    """Offline checks of 26C5035r ABI alignment and the interrupter-0 isochronous drain contract."""

    def test_abi_slot_offsets_and_work_word(self):
        abi = json.loads(DEFAULT_ABI.read_text())
        self.assertEqual(abi['slots'][ISOCHRONOUS_INTERRUPT // 8][2],
                         '__ZN12AppleUSBXHCI20isochronousInterruptEP22IOInterruptEventSourcei')
        self.assertEqual(abi['slots'][PRIMARY_INTERRUPT // 8][2],
                         '__ZN12AppleUSBXHCI16primaryInterruptEP22IOInterruptEventSourcei')
        self.assertEqual(abi['slots'][MANUALLY_PROCESS_INTERRUPTS // 8][2],
                         '__ZN12AppleUSBXHCI25manuallyProcessInterruptsEv')
        self.assertEqual(int(abi['isochronous_work'], 16), ISOCHRONOUS_WORK)
        self.assertEqual(abi['macros']['395'], 'XHCI_PRIMARY_INTERRUPT')
        self.assertIn('interrupter_routing', abi)
        sites = abi['interrupter_routing']['sites']
        self.assertEqual(sites['__ZN30AppleUSBXHCIIsochronousRequest7prepareEv'], {'trb': 3, 'addTD': 2})

    def test_uac_ring_drain_model(self):
        """Model the OUT + feedback IN isochronous completion path driven by interrupter 0 + slot 395."""
        rings = {
            OUT: [{'req': i, 'bus': 0x880000000 | (OUT << 16) | (i << 8), 'done': False, 'ts': 0} for i in range(4)],
            FEEDBACK: [{'req': 10 + i, 'bus': 0x880000000 | (FEEDBACK << 16) | (i << 8), 'done': False, 'ts': 0} for i in range(2)],
        }
        events = [
            (OUT, rings[OUT][0]['bus']),
            (OUT, rings[OUT][1]['bus']),
            (FEEDBACK, rings[FEEDBACK][0]['bus']),
            (OUT, rings[OUT][2]['bus']),
        ]
        clock = 1000
        work_word = 0
        delivered = []

        def base_primary_interrupt():
            nonlocal clock
            while events:
                ep, bus = events.pop(0)
                for item in rings[ep]:
                    if item['bus'] == bus:
                        clock += 1
                        item['done'] = True
                        item['ts'] = clock
                        break

        def isochronous_interrupt():
            nonlocal work_word
            if not (work_word & 1):
                return
            work_word &= ~1
            for ep in (OUT, FEEDBACK):
                while rings[ep] and rings[ep][0]['done']:
                    delivered.append(rings[ep].pop(0))

        # Slot 395: base primary -> OSBitOrAtomic(1, isochronousWork()) -> isochronousInterrupt(nullptr, 0)
        base_primary_interrupt()
        work_word |= 1
        isochronous_interrupt()

        self.assertEqual([d['req'] for d in delivered], [0, 1, 2, 10])
        self.assertEqual(rings[OUT][0]['req'], 3)
        self.assertEqual(rings[FEEDBACK][0]['req'], 11)
        self.assertTrue(all(d['ts'] > 1000 for d in delivered))
        self.assertEqual(work_word, 0)


if __name__ == '__main__':
    if len(sys.argv) >= 2 and sys.argv[1] == '--self-test':
        sys.argv.pop(1)
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(IsochronousSelfTest)
        result = unittest.TextTestRunner(verbosity=1).run(suite)
        sys.exit(0 if result.wasSuccessful() else 1)
    if len(sys.argv) < 2:
        sys.exit('usage: isochronous_completion.py KERNEL_COLLECTION | --self-test')
    kc_path = Path(sys.argv.pop(1))
    try:
        import unicorn  # noqa: F401
    except ModuleNotFoundError:
        sys.exit('unicorn is not installed; install unicorn for full emulation or run with --self-test')
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(_build_unicorn_suite(load(kc_path)))
    result = unittest.TextTestRunner(verbosity=1).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
