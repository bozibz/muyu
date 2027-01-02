#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The 26C5035r IO80211Family / IOSkywalkFamily ABI tool and build-time gates for PianoAirLink.

    awdl-abi.py header        [--abi DATA.json] --out DIR
    awdl-abi.py check-kc      [--abi DATA.json] KC.bin
    awdl-abi.py check-object  [--abi DATA.json] --class PianoAirLinkController|PianoAirLinkInterface|PianoAirLinkInfra OBJECT.o
    awdl-abi.py check-imports [--abi DATA.json] [--descriptor KEXT.json] KC.bin OBJ1.o [OBJ2.o ...]
    awdl-abi.py self-test     [--abi DATA.json]
    awdl-abi.py show          [--abi DATA.json]

Why these gates exist:
  1. The kernel-collection builder checks only inherited vtable targets, not 16-bit arm64e PAC
     diversities, slot counts, pure-virtual residue, or OSMetaClass instance sizes.
  2. Any declaration drift (wrong parameter type, constness, or an __asm__ alias on a virtual
     method) changes the arm64e PAC discriminator and traps on the first virtual dispatch.
  3. Slot numbers never carry across macOS seeds, so the donor kernel collection SHA-256 is
     pinned in drivers/soc/wifi/abi/26C5035r-mac17j.json.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import sys
import tempfile
from pathlib import Path

WIFI_DIR = Path(__file__).resolve().parents[1]
DEFAULT_ABI = WIFI_DIR / 'abi/26C5035r-mac17j.json'
DEFAULT_RADIO_HEADER = WIFI_DIR / 'include/PianoWifiRadio.h'

VTABLE_PREFIX_WORDS = 2
STRUCTOR_SLOTS = (0, 1, 7)
ARM64_RELOC_UNSIGNED = 0
ARM64_RELOC_AUTHENTICATED_POINTER = 11

# Subclass ABI contracts enforced by check-object:
# - base: pinned Apple base class in 26C5035r-mac17j.json
# - required_overrides: non-pure slots that the subclass MUST override
# - allowed_overrides: non-pure slots that the subclass MAY override
SUBCLASS_CONTRACTS = {
    'PianoAirLinkController': {
        'base': 'IO80211Controller',
        'required_overrides': frozenset({
            22,   # free
            189,  # probe
            190,  # start
            191,  # stop
            362,  # getHardwareAddress(IOEthernetAddress *)
            401,  # createWorkQueue
            403,  # getWorkQueue
            429,  # getLogPipes
        }),
        'allowed_overrides': frozenset({
            22,   # free
            189,  # probe
            190,  # start
            191,  # stop
            362,  # getHardwareAddress(IOEthernetAddress *)
            401,  # createWorkQueue
            403,  # getWorkQueue
            429,  # getLogPipes
            449,  # createVirtualInterface
        }),
    },
    'PianoAirLinkInterface': {
        'base': 'IO80211AWDLProtocol',
        'required_overrides': frozenset({
            272,  # enable (event-driven Skywalk queue/link bring-up)
            273,  # disable (event-driven Skywalk queue/link teardown)
            492,  # configureIfnet (forces MTU 1500 instead of non-AppleBCMWLANCore 1484 default)
        }),
        'allowed_overrides': frozenset({
            22,   # free
            272,  # enable
            273,  # disable
            445,  # getTxPacketPool (provides Skywalk pool to IO80211VirtualInterface::allocBpfResources)
            446,  # getRxPacketPool
            492,  # configureIfnet
        }),
    },
    'PianoAirLinkInfra': {
        'base': 'IO80211InfraProtocol',
        'required_overrides': frozenset({
            22,   # free
            293,  # getBSDInterface (en0's ifnet while the shadow takes its name, null otherwise)
            366,  # postMessage (no-op on shadow interface without Skywalk/WCL)
            367,  # postMessageOutOfOrder
            381,  # linkState (reports live PianoWifi en0 STA link state)
            382,  # setScanningState (no-op without _workLoop)
            383,  # setDataPathState (no-op without _workLoop)
            385,  # getController (returns owning PianoAirLinkController without BSD attach)
            386,  # updateLinkParameters (no-op without _commandGate; called by AWDLPeerManager)
            387,  # updateInterfaceCoexRiskPct (no-op without _commandGate)
            388,  # setLQM (no-op without _commandGate)
            389,  # updateLinkStatus (no-op without _commandGate)
            390,  # updateLinkStatusGated (no-op without _commandGate)
            439,  # getAssocState (reports live PianoWifi en0 STA association state)
        }),
        'allowed_overrides': frozenset({
            22, 293, 366, 367, 381, 382, 383, 385, 386, 387, 388, 389, 390, 439,
        }),
    },
}

# Verified base classes checked against the donor kernel collection in check-kc.
KC_CHECK_CLASSES = (
    'IO80211Controller',
    'IO80211SkywalkInterface',
    'IO80211VirtualInterface',
    'IO80211AWDLProtocol',
    'IO80211InfraInterface',
    'IO80211InfraProtocol',
)
# Their bases, which only the generated headers read; check-kc verifies them too, so every slot, diversity, symbol and size in
# the manifest is re-derived from the pinned collection (only pure_slots' declarations are not in it).
HEADER_BASE_CLASSES = (
    'IOEthernetController',
    'IOSkywalkInterface',
    'IOSkywalkNetworkInterface',
    'IOSkywalkEthernetInterface',
)

# Built-in XNU/IOKit/IONetworkingFamily base types already declared by system headers.
PREDECLARED_TYPES = frozenset({
    'IOCommandGate',
    'IOEthernetAddress',
    'IOEthernetController',
    'IOMemoryDescriptor',
    'IONetworkController',
    'IONetworkInterface',
    'IONetworkMedium',
    'IOReportChannelList',
    'IORegistryEntry',
    'IOService',
    'IOUserClient',
    'IOWorkLoop',
    'OSDictionary',
    'OSMetaClass',
    'OSMetaClassBase',
    'OSObject',
    'OSString',
    'OSSymbol',
    'IOReturn',
    'SInt32',
    'UInt32',
    'UInt64',
    '__mbuf',
    'task',
})

# Enum types passed by value in IO80211Controller / IO80211SkywalkInterface / IO80211VirtualInterface.
ENUM_TYPES = frozenset({
    'IO80211CountryCodeOp',
    'IO80211FeatureCode',
    'IO80211LinkState',
    'apple80211_wme_ac',
})

# Class vs struct forward declarations (kept clean and consistent with Apple headers).
CLASS_TYPES = frozenset({
    'CCDataStream',
    'CCFaultReporter',
    'CCLogStream',
    'CCPipe',
    'CCStream',
    'CommonFaultReporter',
    'FlowIdMetadata',
    'IO80211APIUserClient',
    'IO80211Controller',
    'IO80211FaultReporter',
    'IO80211FlowQueue',
    'IO80211FlowQueueHash',
    'IO80211FlowQueueLegacy',
    'IO80211InterfaceAVCAdvisory',
    'IO80211NetworkPacket',
    'IO80211Peer',
    'IO80211PeerManager',
    'IO80211PostOffice',
    'IO80211RecursiveLock',
    'IO80211SkywalkInterface',
    'IO80211InfraInterface',
    'IO80211InfraProtocol',
    'IO80211VirtualInterface',
    'IO80211WorkQueue',
    'IOSkywalkEthernetInterface',
    'IOSkywalkInterface',
    'IOSkywalkLogicalLink',
    'IOSkywalkNetworkInterface',
    'IOSkywalkPacket',
    'IOSkywalkPacketBufferPool',
    'IOSkywalkPacketQueue',
})

# Exact return types required for overridden XNU/IONetworkingFamily/IOSkywalk methods and callable
# public virtuals. Declaration-only private slots default to 'void' (return types do not affect
# Itanium name mangling or arm64e PAC vtable discriminators).
RETURN_TYPES = {
    # OSObject / IOService / IOEthernetController overrides
    'free()': 'void',
    'init()': 'bool',
    'init(OSDictionary*)': 'bool',
    'willTerminate(IOService*, unsigned int)': 'bool',
    'didTerminate(IOService*, unsigned int, bool*)': 'bool',
    'configureReport(IOReportChannelList*, unsigned int, void*, void*)': 'IOReturn',
    'updateReport(IOReportChannelList*, unsigned int, void*, void*)': 'IOReturn',
    'start(IOService*)': 'bool',
    'stop(IOService*)': 'void',
    'handleOpen(IOService*, unsigned int, void*)': 'bool',
    'handleClose(IOService*, unsigned int)': 'void',
    'handleIsOpen(IOService const*) const': 'bool',
    'terminate(unsigned int)': 'bool',
    'attach(IOService*)': 'bool',
    'detach(IOService*)': 'void',
    'getWorkLoop() const': 'IOWorkLoop *',
    'newUserClient(task*, void*, unsigned int, OSDictionary*, IOUserClient**)': 'IOReturn',
    'stringFromReturn(int)': 'const char *',
    'errnoFromReturn(int)': 'int',
    'joinPMtree(IOService*)': 'void',
    'setAggressiveness(unsigned long, unsigned long)': 'IOReturn',
    'setPowerState(unsigned long, IOService*)': 'IOReturn',
    'maxCapabilityForDomainState(unsigned long)': 'unsigned long',
    'initialPowerStateForDomainState(unsigned long)': 'unsigned long',
    'getFeatures() const': 'UInt32',
    'newVendorString() const': 'const OSString *',
    'newModelString() const': 'const OSString *',
    'createWorkLoop()': 'bool',
    'getHardwareAddress(IOEthernetAddress*)': 'IOReturn',
    'setMulticastMode(bool)': 'IOReturn',
    'setPromiscuousMode(bool)': 'IOReturn',
    # IO80211Controller introduced virtuals
    'createWorkQueue()': 'bool',
    'debugStateInit()': 'void',
    'getWorkQueue() const': 'IO80211WorkQueue *',
    'requestPacketTx(void*, unsigned int)': 'void',
    'getIO80211CommandGate() const': 'IOCommandGate *',
    'getPrimarySkywalkInterface()': 'IO80211SkywalkInterface *',
    'bpfOutputPacket(OSObject*, unsigned int, __mbuf*)': 'int',
    'monitorModeSetEnabled(bool, unsigned int)': 'SInt32',
    'hardwareOutputQueueDepth()': 'UInt32',
    'performCountryCodeOperation(IO80211CountryCodeOp)': 'SInt32',
    'dataLinkLayerAttachComplete()': 'void',
    'enableFeature(IO80211FeatureCode, void*)': 'SInt32',
    'getPLATFORM_CONFIG(IO80211SkywalkInterface*, apple80211_platform_config*)': 'IOReturn',
    'enableVirtualInterface(IO80211VirtualInterface*)': 'SInt32',
    'disableVirtualInterface(IO80211VirtualInterface*)': 'SInt32',
    'requiresExplicitMBufRelease()': 'bool',
    'flowIdSupported()': 'bool',
    'requestFlowQueue(FlowIdMetadata const*)': 'IO80211FlowQueueLegacy *',
    'releaseFlowQueue(IO80211FlowQueue*)': 'void',
    'getLogPipes(CCPipe**, CCPipe**, CCPipe**)': 'bool',
    'enableFeatureForLoggingFlags(unsigned long long)': 'void',
    'requestQueueSizeAndTimeout(unsigned short*, unsigned short*)': 'IOReturn',
    'enablePacketTimestamping()': 'IOReturn',
    'disablePacketTimestamping()': 'IOReturn',
    'getPacketTSCounter()': 'unsigned int',
    'getDriverTextLog()': 'void *',
    'selfDiagnosticsReport(int, char const*, unsigned int)': 'UInt32',
    'allocIO80211RecursiveLock()': 'IO80211RecursiveLock *',
    'getDataQueueDepth(OSObject*)': 'UInt32',
    'wasDynSARInFailSafeMode()': 'bool',
    'updateAdvisoryScoresIfNeed()': 'void',
    'getAVCAdvisoryInfo(IO80211InterfaceAVCAdvisory*)': 'UInt64',
    'getActionFramePoolCapacity()': 'UInt32',
    'getPostOffice()': 'IO80211PostOffice *',
    'CreatePostOffice()': 'bool',
    'attachInterface(OSObject*, IOService*)': 'bool',
    'detachInterface(OSObject*, bool)': 'void',
    'createVirtualInterface(ether_addr*, unsigned int)': 'IO80211VirtualInterface *',
    'attachVirtualInterface(IO80211VirtualInterface**, ether_addr*, unsigned int, bool)': 'bool',
    'detachVirtualInterface(IO80211VirtualInterface*, bool)': 'bool',
    'setMulticastList(ether_addr const*, unsigned int)': 'IOReturn',
    'getTotalRxUnicastFrames(apple80211_tracker_stats&)': 'void',
    'reportsPerInterfacePeerCacheLimits()': 'bool',
    # IOSkywalk* / IO80211VirtualInterface introduced virtuals
    'getBSDInterface() const': '__ifnet *',
    'enable(unsigned int)': 'IOReturn',
    'disable(unsigned int)': 'IOReturn',
    'initBSDInterfaceParameters(ifnet_init_eparams*, sockaddr_dl**)': 'SInt32',
    'getHardwareAddress(ether_addr*)': 'IOReturn',
    'setHardwareAddress(ether_addr*)': 'IOReturn',
    'init(IOService*, ether_addr*)': 'bool',
    'init(IO80211Controller*, ether_addr*, unsigned int, char const*)': 'bool',
    'postMessage(unsigned int, void*, unsigned long, bool)': 'void',
    'postMessageOutOfOrder(unsigned int, void*, unsigned long, bool)': 'void',
    'linkState()': 'IO80211LinkState',
    'setScanningState(unsigned int, bool, apple80211_scan_data*, int)': 'void',
    'setDataPathState(bool)': 'void',
    'getTxPacketPool()': 'IOSkywalkPacketBufferPool *',
    'getRxPacketPool()': 'IOSkywalkPacketBufferPool *',
    'getController()': 'IO80211Controller *',
    'updateLinkParameters(apple80211_interface_availability*)': 'IOReturn',
    'updateInterfaceCoexRiskPct(unsigned long long)': 'void',
    'setLQM(unsigned long long)': 'void',
    'updateLinkStatus()': 'void',
    'updateLinkStatusGated()': 'void',
    'getAssocState()': 'bool',
    'setLinkState(IO80211LinkState, unsigned int)': 'void',
    'configureIfnet()': 'void',
}

# Methods exposed as public: on each generated class so subclasses can override or invoke them
# without triggering access-control errors (access specifiers never affect mangling or PAC).
PUBLIC_METHODS = {
    'IO80211Controller': frozenset({
        'free', 'init', 'configureReport', 'updateReport', 'start', 'stop', 'getWorkLoop',
        'stringFromReturn', 'errnoFromReturn', 'getFeatures', 'newVendorString', 'newModelString',
        'createWorkLoop', 'getHardwareAddress', 'setMulticastMode', 'setPromiscuousMode',
        'isCommandProhibited', 'createWorkQueue', 'debugStateInit', 'getWorkQueue',
        'requestPacketTx', 'getIO80211CommandGate', 'getPrimarySkywalkInterface',
        'bpfOutputPacket', 'monitorModeSetEnabled', 'handleCardSpecific',
        'hardwareOutputQueueDepth', 'performCountryCodeOperation', 'dataLinkLayerAttachComplete',
        'enableFeature', 'getDRIVER_VERSION', 'getHARDWARE_VERSION', 'getCARD_CAPABILITIES',
        'getPOWER', 'setPOWER', 'getCOUNTRY_CODE', 'setCOUNTRY_CODE', 'setGET_DEBUG_INFO',
        'enableVirtualInterface', 'disableVirtualInterface', 'requiresExplicitMBufRelease',
        'flowIdSupported', 'requestFlowQueue', 'releaseFlowQueue', 'getLogPipes', 'getLogger',
        'enableFeatureForLoggingFlags', 'requestQueueSizeAndTimeout', 'enablePacketTimestamping',
        'disablePacketTimestamping', 'getPacketTSCounter', 'getDriverTextLog',
        'selfDiagnosticsReport', 'getFaultReporterFromDriver', 'attachInterface',
        'detachInterface', 'createVirtualInterface', 'attachVirtualInterface',
        'detachVirtualInterface',
    }),
    'IOSkywalkInterface': frozenset({'free', 'init'}),
    'IOSkywalkNetworkInterface': frozenset({'free', 'init', 'stop'}),
    'IOSkywalkEthernetInterface': frozenset({'free', 'init', 'getHardwareAddress', 'setHardwareAddress'}),
    'IO80211SkywalkInterface': frozenset({
        'free', 'init', 'start', 'stop', 'enable', 'disable', 'getHardwareAddress', 'setHardwareAddress',
        'postMessage', 'postMessageOutOfOrder', 'linkState', 'setScanningState', 'setDataPathState',
        'getTxPacketPool', 'getRxPacketPool', 'getController', 'updateLinkParameters',
        'updateInterfaceCoexRiskPct', 'setLQM', 'updateLinkStatus', 'updateLinkStatusGated', 'getAssocState',
    }),
    'IO80211VirtualInterface': frozenset({
        'free', 'init', 'start', 'stop', 'attach', 'detach', 'enable',
        'configureIfnet', 'postMessage', 'setLinkState', 'setMacAddress',
    }),
    'IO80211AWDLProtocol': frozenset(),  # all pure slots are emitted public
    'IO80211InfraInterface': frozenset({
        'free', 'init', 'postMessage', 'postMessageOutOfOrder', 'linkState',
        'setScanningState', 'setDataPathState', 'updateLinkParameters',
        'updateInterfaceCoexRiskPct', 'setLQM', 'updateLinkStatus', 'updateLinkStatusGated',
        'getAssocState', 'setMacAddress',
    }),
    'IO80211InfraProtocol': frozenset(),  # all pure slots are emitted public
}

KERNEL_PREFIXES = (
    '__ZN8OSObject', '__ZNK8OSObject',
    '__ZN15OSMetaClassBase', '__ZNK15OSMetaClassBase',
    '__ZN15IORegistryEntry', '__ZNK15IORegistryEntry',
    '__ZN9IOService', '__ZNK9IOService',
)


class Refused(Exception):
    pass


# ----------------------------------------------------------------------------------------------- manifest loading
def load_abi(path):
    abi = json.loads(Path(path).read_text())
    classes = abi.get('classes', {})
    expected = {
        'IO80211Controller': (471, 400, 0x128, 12),
        'IO80211SkywalkInterface': (475, 364, 0x128, 0),
        'IO80211VirtualInterface': (521, 475, 0x130, 1),
        'IO80211AWDLProtocol': (585, 521, 0x130, 65),
        'IO80211InfraInterface': (484, 475, 0x130, 1),
        'IO80211InfraProtocol': (690, 484, 0x130, 207),
    }
    for cls, (slots, base, size, pure) in expected.items():
        if cls not in classes:
            raise Refused(f'{path}: missing class {cls}')
        info = classes[cls]
        if (len(info['slots']), info['base_slots'], int(info['instance_size'], 16), info['pure_count']) != (slots, base, size, pure):
            raise Refused(
                f'{path}: {cls} has ({len(info["slots"])}, base {info["base_slots"]}, '
                f'size {info["instance_size"]}, pure {info["pure_count"]}), expected '
                f'({slots}, base {base}, size {size:#x}, pure {pure})'
            )
    return abi


# ----------------------------------------------------------------------------------- Itanium C++ signature decoder
_BUILTINS = {
    'v': 'void',
    'b': 'bool',
    'c': 'char',
    'a': 'signed char',
    'h': 'unsigned char',
    's': 'short',
    't': 'unsigned short',
    'i': 'int',
    'j': 'unsigned int',
    'l': 'long',
    'm': 'unsigned long',
    'x': 'long long',
    'y': 'unsigned long long',
}


def decode_member_symbol(sym):
    """Decode an Itanium-mangled non-template member function symbol into (class, method, params, is_const)."""
    if not sym.startswith('__ZN'):
        raise Refused(f'cannot decode non-nested symbol {sym}')
    pos = 4
    is_const = False
    if pos < len(sym) and sym[pos] == 'K':
        is_const = True
        pos += 1

    subs = []

    def read_source_name():
        nonlocal pos
        start = pos
        while pos < len(sym) and sym[pos].isdigit():
            pos += 1
        if pos == start:
            raise Refused(f'expected length in {sym} at {pos}')
        length = int(sym[start:pos])
        name = sym[pos:pos + length]
        pos += length
        return name

    # Parse nested class::method name
    cls_name = read_source_name()
    subs.append(cls_name)
    method_name = read_source_name()
    if pos >= len(sym) or sym[pos] != 'E':
        raise Refused(f'expected E closing nested name in {sym} at {pos}')
    pos += 1

    def read_sub():
        nonlocal pos
        pos += 1  # skip 'S'
        if sym[pos] == '_':
            pos += 1
            return subs[0]
        end = sym.index('_', pos)
        seq_str = sym[pos:end]
        pos = end + 1
        idx = int(seq_str, 36) + 1
        return subs[idx]

    def read_type():
        nonlocal pos
        ch = sym[pos]
        if ch in _BUILTINS:
            pos += 1
            return _BUILTINS[ch]
        if ch == 'P':
            pos += 1
            inner = read_type()
            res = f'{inner}*'
            subs.append(res)
            return res
        if ch == 'R':
            pos += 1
            inner = read_type()
            res = f'{inner}&'
            subs.append(res)
            return res
        if ch == 'K':
            pos += 1
            inner = read_type()
            res = f'{inner} const'
            subs.append(res)
            return res
        if ch == 'S':
            return read_sub()
        if ch == 'N':
            pos += 1
            parts = []
            while sym[pos] != 'E':
                if sym[pos] == 'S':
                    parts.append(read_sub())
                else:
                    parts.append(read_source_name())
                    subs.append('::'.join(parts))
            pos += 1
            return '::'.join(parts)
        if ch.isdigit():
            name = read_source_name()
            subs.append(name)
            return name
        raise Refused(f'unsupported mangled token {ch!r} in {sym} at {pos}')

    params = []
    while pos < len(sym):
        params.append(read_type())
    if params == ['void']:
        params = []
    return cls_name, method_name, params, is_const


def extract_referenced_types(params):
    """Collect bare identifier type names from decoded parameter types."""
    found = set()
    builtin_words = {
        'void', 'bool', 'char', 'signed', 'unsigned', 'short', 'int', 'long', 'const',
    }
    for param in params:
        cleaned = param.replace('*', ' ').replace('&', ' ')
        for tok in cleaned.split():
            if tok in builtin_words:
                continue
            if '::' in tok:
                continue
            found.add(tok)
    return found


def render_class_block(abi, cls, parent, include_nested=()):
    """Render one C++ abstract base class block matching the exact 26C5035r vtable layout."""
    info = abi['classes'][cls]
    slots = info['slots']
    base_slots = info['base_slots']
    size = int(info['instance_size'], 16)
    pure_slots = {int(k): v for k, v in info.get('pure_slots', {}).items()}
    public_set = PUBLIC_METHODS.get(cls, frozenset())

    parent_slots = abi['classes'][parent]['slots'] if parent in abi['classes'] else None
    parent_size_expr = f'sizeof({parent})'

    # 1. Overridden slots (0..base_slots-1, excluding destructors/getMetaClass 0, 1, 7)
    overrides = []
    for idx in range(base_slots):
        if idx in STRUCTOR_SLOTS:
            continue
        sym = slots[idx][2]
        if parent_slots is not None:
            if sym == parent_slots[idx][2]:
                continue
        else:
            if sym.startswith(KERNEL_PREFIXES):
                continue
        if sym == '___cxa_pure_virtual':
            raise Refused(f'{cls}: unexpected pure virtual override at slot {idx}')
        overrides.append((idx, sym))

    # 2. Newly introduced slots (base_slots..len(slots)-1)
    introduced = []
    for idx in range(base_slots, len(slots)):
        sym = slots[idx][2]
        introduced.append((idx, sym))

    ref_types = set()
    lines = [
        f'class {cls} : public {parent} {{',
        f'  OSDeclareAbstractStructors({cls})',
    ]
    if include_nested:
        lines.append('public:')
        for nested in include_nested:
            lines.append(f'  struct {nested};')

    current_access = None

    def set_access(acc):
        nonlocal current_access
        if current_access != acc:
            lines.append(f'{acc}:')
            current_access = acc

    for idx, sym in overrides:
        _, method, params, is_const = decode_member_symbol(sym)
        ref_types |= extract_referenced_types(params)
        sig_key = f'{method}({", ".join(params)}){" const" if is_const else ""}'
        ret = RETURN_TYPES.get(sig_key, 'void')
        ref_types |= extract_referenced_types([ret])
        acc = 'public' if method in public_set else 'private'
        set_access(acc)
        const_q = ' const' if is_const else ''
        lines.append(f'  virtual {ret} {method}({", ".join(params)}){const_q} override;')

    for idx, sym in introduced:
        if sym == '___cxa_pure_virtual':
            if idx in pure_slots:
                sig = pure_slots[idx]['signature']
                # Collect parameter type names from signature
                m = re.search(r'\(([^)]*)\)', sig)
                if m and m.group(1).strip():
                    ref_types |= extract_referenced_types([p.strip() for p in m.group(1).split(',')])
                acc = 'public'
                set_access(acc)
                lines.append(f'  {sig}')
            else:
                # Pure slot on an intermediate base class (IOSkywalkInterface::enable/disable,
                # IOSkywalkNetworkInterface::initBSDInterfaceParameters): derive from concrete child.
                child_sig = _find_pure_intro_in_children(abi, cls, idx)
                _, method, params, is_const = decode_member_symbol(child_sig)
                ref_types |= extract_referenced_types(params)
                sig_key = f'{method}({", ".join(params)}){" const" if is_const else ""}'
                ret = RETURN_TYPES.get(sig_key, 'void')
                ref_types |= extract_referenced_types([ret])
                set_access('private')
                const_q = ' const' if is_const else ''
                lines.append(f'  virtual {ret} {method}({", ".join(params)}){const_q} = 0;')
        else:
            _, method, params, is_const = decode_member_symbol(sym)
            ref_types |= extract_referenced_types(params)
            sig_key = f'{method}({", ".join(params)}){" const" if is_const else ""}'
            ret = RETURN_TYPES.get(sig_key, 'void')
            ref_types |= extract_referenced_types([ret])
            acc = 'public' if method in public_set else 'private'
            set_access(acc)
            const_q = ' const' if is_const else ''
            lines.append(f'  virtual {ret} {method}({", ".join(params)}){const_q};')

    parent_size = int(abi['classes'][parent]['instance_size'], 16) if parent in abi['classes'] else None
    if parent_size is None or size > parent_size:
        set_access('private')
        lines.append(f'  unsigned char appleStorage_[{size} - {parent_size_expr}];')
    lines.append('};')
    lines.append(f'static_assert(sizeof({cls}) == {size}, "26C5035r {cls} instance size mismatch");')
    return '\n'.join(lines), ref_types


def _find_pure_intro_in_children(abi, cls, slot):
    """Find the concrete subclass symbol implementing a pure virtual introduced on an intermediate base."""
    child_chain = {
        'IOSkywalkInterface': ('IOSkywalkNetworkInterface', 'IOSkywalkEthernetInterface'),
        'IOSkywalkNetworkInterface': ('IOSkywalkEthernetInterface',),
    }
    for child in child_chain.get(cls, ()):
        sym = abi['classes'][child]['slots'][slot][2]
        if sym != '___cxa_pure_virtual':
            return sym
    raise Refused(f'{cls}: pure slot {slot} has no signature in manifest or child classes')


def render_forward_decls(types, exclude=frozenset()):
    out = []
    for name in sorted(types - PREDECLARED_TYPES - exclude):
        if name in ENUM_TYPES:
            out.append(f'enum {name} : unsigned int;')
        elif name in CLASS_TYPES:
            out.append(f'class {name};')
        else:
            out.append(f'struct {name};')
    return '\n'.join(out)


def generate_controller_header(abi):
    block, ref_types = render_class_block(abi, 'IO80211Controller', 'IOEthernetController')
    extra_types = {
        'CCDataStream', 'CCFaultReporter', 'CCLogStream', 'CCPipe', 'CCStream',
        'CommonFaultReporter', 'IO80211FaultReporter', 'IO80211FlowQueueLegacy',
        'IO80211WorkQueue',
    }
    fwd = render_forward_decls(ref_types | extra_types, exclude={'IO80211Controller'})
    return (
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
        '// Generated by drivers/soc/wifi/tooling/awdl-abi.py from drivers/soc/wifi/abi/26C5035r-mac17j.json.\n'
        '// Build output pinned to macOS 27.3 (26C5035r, mac17j). Virtual declarations use Apple C++ names verbatim.\n'
        '#pragma once\n'
        '\n'
        '#define __PRIVATE_SPI__\n'
        '#include <IOKit/network/IOEthernetController.h>\n'
        '#undef __PRIVATE_SPI__\n'
        '\n'
        f'{fwd}\n'
        '\n'
        f'{block}\n'
    )


def generate_awdl_header(abi):
    chain = [
        ('IOSkywalkInterface', 'IOService', ()),
        ('IOSkywalkNetworkInterface', 'IOSkywalkInterface', ('IOSkywalkTSOOptions', 'RegistrationInfo')),
        ('IOSkywalkEthernetInterface', 'IOSkywalkNetworkInterface', ()),
        ('IO80211SkywalkInterface', 'IOSkywalkEthernetInterface', ()),
        ('IO80211VirtualInterface', 'IO80211SkywalkInterface', ()),
        ('IO80211AWDLProtocol', 'IO80211VirtualInterface', ()),
    ]
    blocks = []
    all_refs = set()
    defined = set()
    for cls, parent, nested in chain:
        block, refs = render_class_block(abi, cls, parent, include_nested=nested)
        blocks.append(block)
        all_refs |= refs
        defined.add(cls)
    fwd = render_forward_decls(all_refs, exclude=defined)
    return (
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
        '// Generated by drivers/soc/wifi/tooling/awdl-abi.py from drivers/soc/wifi/abi/26C5035r-mac17j.json.\n'
        '// Build output pinned to macOS 27.3 (26C5035r, mac17j). Virtual declarations use Apple C++ names verbatim.\n'
        '#pragma once\n'
        '\n'
        '#include <IOKit/IOService.h>\n'
        '\n'
        f'{fwd}\n'
        '\n'
        + '\n\n'.join(blocks)
        + '\n'
    )


def generate_infra_header(abi):
    chain = [
        ('IO80211InfraInterface', 'IO80211SkywalkInterface', ()),
        ('IO80211InfraProtocol', 'IO80211InfraInterface', ()),
    ]
    blocks = []
    all_refs = set()
    defined = {
        'IOSkywalkInterface', 'IOSkywalkNetworkInterface', 'IOSkywalkEthernetInterface',
        'IO80211SkywalkInterface', 'IO80211VirtualInterface', 'IO80211AWDLProtocol',
    }
    for cls, parent, nested in chain:
        block, refs = render_class_block(abi, cls, parent, include_nested=nested)
        blocks.append(block)
        all_refs |= refs
        defined.add(cls)
    fwd = render_forward_decls(all_refs, exclude=defined)
    return (
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
        '// Generated by drivers/soc/wifi/tooling/awdl-abi.py from drivers/soc/wifi/abi/26C5035r-mac17j.json.\n'
        '// Build output pinned to macOS 27.3 (26C5035r, mac17j). Virtual declarations use Apple C++ names verbatim.\n'
        '#pragma once\n'
        '\n'
        '#include "AppleAwdlProtocol26C5035r.h"\n'
        '\n'
        f'{fwd}\n'
        '\n'
        + '\n\n'.join(blocks)
        + '\n'
    )


def generate_infra_stubs(abi):
    """Emit guarded override declarations/definitions for IO80211InfraProtocol pure virtuals."""
    pure = abi['classes']['IO80211InfraProtocol']['pure_slots']
    decl_lines = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated guarded declarations for IO80211InfraProtocol pure virtual stubs.',
    ]
    def_lines = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        '// Generated guarded kIOReturnUnsupported definitions for IO80211InfraProtocol pure virtual stubs.',
    ]
    for slot_s, entry in sorted(pure.items(), key=lambda kv: int(kv[0])):
        meth = entry['method']
        sig = entry['signature']
        assert sig.startswith('virtual IOReturn ') and sig.endswith(' = 0;'), f'unexpected pure sig {sig}'
        body_sig = sig[len('virtual IOReturn '):-len(' = 0;')]
        guard = f'PIANO_INFRA_IMPL_{meth}'
        decl_lines.append(f'#ifndef {guard}')
        decl_lines.append(f'  IOReturn {body_sig} override;')
        decl_lines.append('#endif')
        def_lines.append(f'#ifndef {guard}')
        def_lines.append(f'IOReturn PianoAirLinkInfra::{body_sig} {{ return kIOReturnUnsupported; }}')
        def_lines.append('#endif')
    return '\n'.join(decl_lines) + '\n', '\n'.join(def_lines) + '\n'


def write_headers(abi, out_dir):
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    ctrl_path = out / 'AppleController26C5035r.h'
    awdl_path = out / 'AppleAwdlProtocol26C5035r.h'
    infra_path = out / 'AppleInfraProtocol26C5035r.h'
    stubs_decl_path = out / 'AppleInfraStubsDecl26C5035r.inc'
    stubs_def_path = out / 'AppleInfraStubsDef26C5035r.inc'
    ctrl_path.write_text(generate_controller_header(abi))
    awdl_path.write_text(generate_awdl_header(abi))
    infra_path.write_text(generate_infra_header(abi))
    s_decl, s_def = generate_infra_stubs(abi)
    stubs_decl_path.write_text(s_decl)
    stubs_def_path.write_text(s_def)
    return ctrl_path, awdl_path, infra_path


# --------------------------------------------------------------------------------- fileset kernelcache reader
class FilesetKernelcache:
    """Minimal self-contained arm64e MH_FILESET kernelcache parser (fallback when fileset_kc is absent)."""

    def __init__(self, data):
        self.data = data
        magic, cpu, _sub, ftype, ncmds, _scmds, _flags, _r = struct.unpack_from('<8I', data, 0)
        if magic != 0xfeedfacf or cpu != 0x0100000c or ftype != 0x0c:
            raise Refused('not an arm64 MH_FILESET kernelcache')
        self.segments = []
        self.entries = {}
        self.fixups_off = None
        off = 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from('<II', data, off)
            if cmd == 0x19:  # LC_SEGMENT_64
                name, va, vmsize, fileoff, filesize = struct.unpack_from('<16s4Q', data, off + 8)
                self.segments.append({
                    'name': name.split(b'\0')[0].decode('ascii', 'replace'),
                    'va': va,
                    'size': vmsize,
                    'fileoff': fileoff,
                    'filesize': filesize,
                })
            elif cmd == 0x80000035:  # LC_FILESET_ENTRY
                va, fileoff, str_off = struct.unpack_from('<QQI', data, off + 8)
                raw = data[off + str_off:off + cmdsize]
                eid = raw.split(b'\0')[0].decode('ascii', 'replace')
                self.entries[eid] = {'va': va, 'fileoff': fileoff}
            elif cmd == 0x80000034:  # LC_DYLD_CHAINED_FIXUPS
                self.fixups_off = struct.unpack_from('<I', data, off + 8)[0]
            off += cmdsize
        text_seg = next((s for s in self.segments if s['name'] == '__TEXT'), None)
        if text_seg is None:
            raise Refused('kernelcache has no __TEXT segment')
        self.base = text_seg['va']

    def file_offset(self, va):
        for s in self.segments:
            if s['va'] <= va < s['va'] + s['filesize']:
                return s['fileoff'] + (va - s['va'])
        return None

    def va_for_offset(self, fileoff):
        for s in self.segments:
            if s['fileoff'] <= fileoff < s['fileoff'] + s['filesize']:
                return s['va'] + (fileoff - s['fileoff'])
        return self.base + fileoff

    def macho(self, bundle_id):
        if bundle_id not in self.entries:
            raise Refused(f'bundle {bundle_id} not present in kernelcache')
        at = self.entries[bundle_id]['fileoff']
        magic, _cpu, _sub, _ft, ncmds, _sc, _fl, _r = struct.unpack_from('<8I', self.data, at)
        if magic != 0xfeedfacf:
            raise Refused(f'entry {bundle_id} is not a 64-bit Mach-O')
        symtab = None
        off = at + 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from('<II', self.data, off)
            if cmd == 2:  # LC_SYMTAB
                symtab = struct.unpack_from('<4I', self.data, off + 8)
            off += cmdsize
        return {'symtab': symtab}

    def symbols(self, macho_info):
        symtab = macho_info.get('symtab')
        if not symtab:
            return []
        symoff, nsyms, stroff, strsize = symtab
        strings = self.data[stroff:stroff + strsize]
        out = []
        for i in range(nsyms):
            strx, ntype, nsect, ndesc, nvalue = struct.unpack_from('<IBBHQ', self.data, symoff + i * 16)
            end = strings.index(b'\0', strx)
            out.append((strings[strx:end].decode('utf-8', 'replace'), ntype, nsect, ndesc, nvalue))
        return out

    def chained_sites(self):
        if self.fixups_off is None:
            return
        fo = self.fixups_off
        _ver, starts_off = struct.unpack_from('<II', self.data, fo)
        starts_at = fo + starts_off
        seg_count = struct.unpack_from('<I', self.data, starts_at)[0]
        seg_offs = struct.unpack_from(f'<{seg_count}I', self.data, starts_at + 4)
        for seg_off in seg_offs:
            if seg_off == 0:
                continue
            si = starts_at + seg_off
            _sz, page_size, ptr_fmt, seg_fileoff, _max_ptr, page_count = struct.unpack_from('<IHHQIH', self.data, si)
            page_starts = struct.unpack_from(f'<{page_count}H', self.data, si + 22)
            stride = 4 if ptr_fmt in (7, 8) else 8
            for page_idx, first in enumerate(page_starts):
                if first == 0xffff:
                    continue
                cur = seg_fileoff + page_idx * page_size + first
                while True:
                    raw = struct.unpack_from('<Q', self.data, cur)[0]
                    site_va = self.va_for_offset(cur)
                    if ptr_fmt == 8:  # DYLD_CHAINED_PTR_64_KERNEL_CACHE
                        target = self.base + (raw & 0x3fffffff)
                        diversity = (raw >> 32) & 0xffff
                        addr_div = bool((raw >> 48) & 1)
                        key = (raw >> 49) & 3
                        nxt = (raw >> 51) & 0xfff
                        auth = bool((raw >> 63) & 1)
                    elif ptr_fmt == 7:  # DYLD_CHAINED_PTR_ARM64E_KERNEL
                        auth = bool((raw >> 63) & 1)
                        nxt = (raw >> 51) & 0x7ff
                        if auth:
                            target = self.base + (raw & 0xffffffff)
                            diversity = (raw >> 32) & 0xffff
                            addr_div = bool((raw >> 48) & 1)
                            key = (raw >> 49) & 3
                        else:
                            target = self.base + (raw & 0x7ffffffffff)
                            diversity, addr_div, key = 0, False, 0
                    else:
                        raise Refused(f'unsupported chained pointer format {ptr_fmt}')
                    yield site_va, raw, target, auth, diversity, addr_div, key
                    if nxt == 0:
                        break
                    cur += nxt * stride


def open_kernelcache(kc_path):
    """Open KC.bin using builder's fileset_kc if available, else the built-in FilesetKernelcache."""
    raw = Path(kc_path).read_bytes()
    candidates = []
    env_tree = os.environ.get('ERHAI_K27_TREE')
    if env_tree:
        candidates.append(Path(env_tree) / 'scripts')
    candidates.append(Path.cwd() / 'scripts')
    for scripts_dir in candidates:
        if (scripts_dir / 'fileset_kc.py').is_file():
            if str(scripts_dir) not in sys.path:
                sys.path.insert(0, str(scripts_dir))
            import fileset_kc  # noqa: E402
            return fileset_kc.Kernelcache(raw), raw
    return FilesetKernelcache(raw), raw


# ----------------------------------------------------------------------------- gate 1: donor kernelcache check
def _kc_instance_size(kc, data, cls, bundle):
    want = f'__ZN{len(cls)}{cls}9MetaClassC2Ev'
    found = [v for n, _k, _s, _d, v in kc.symbols(kc.macho(bundle)) if n == want]
    if not found:
        raise Refused(f'kernelcache has no {want} in {bundle}')
    off = kc.file_offset(found[0])
    if off is None:
        raise Refused(f'{want}: virtual address {found[0]:#x} has no file offset')
    size = None
    for i in range(24):
        word = struct.unpack_from('<I', data, off + 4 * i)[0]
        if (word & 0xffe0001f) == 0x52800003:  # movz w3, #imm16
            size = (word >> 5) & 0xffff
        elif (word & 0xffe0001f) == 0x72a00003:  # movk w3, #imm16, lsl #16
            size = (size or 0) | (((word >> 5) & 0xffff) << 16)
        elif (word & 0xfc000000) in (0x14000000, 0x94000000):  # b / bl
            break
    if size is None:
        raise Refused(f'{want}: metaclass constructor passes no literal instance size')
    return size


def check_kc(abi, kc_path, abi_path=DEFAULT_ABI):
    """Verify KC.bin SHA-256, OSMetaClass instance sizes, and all vtable slots/PAC diversities."""
    raw = Path(kc_path).read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    pinned = abi['provenance']['kernelcache_sha256']
    if digest != pinned:
        raise Refused(
            f'{kc_path}: sha256 {digest}, manifest pins {pinned}: rebuild {Path(abi_path).name} '
            f'for this kernel collection (slot numbers never carry across seeds)'
        )
    kc, _ = open_kernelcache(kc_path)
    sites = {}
    for site, _raw, target, auth, diversity, addr_div, key in kc.chained_sites():
        sites[site] = (target, auth, diversity, addr_div, key)

    symbol_of = {}
    order = ['com.apple.kernel'] + [n for n in sorted(kc.entries) if n != 'com.apple.kernel']
    for name in order:
        if name not in kc.entries:
            continue
        for sym, kind, _sect, _desc, value in kc.symbols(kc.macho(name)):
            if (kind & 0x0e) == 0x0e and not (kind & 0xe0):
                symbol_of.setdefault(value, sym)

    checked_summary = []
    for cls in KC_CHECK_CLASSES + HEADER_BASE_CLASSES:
        info = abi['classes'][cls]
        point = int(info['vtable_address_point'], 16)
        for slot, want in enumerate(info['slots']):
            site = sites.get(point + 8 * slot)
            if site is None:
                raise Refused(f'{cls} slot {slot}: no chained fixup at {point + 8 * slot:#x}')
            target, auth, diversity, addr_div, key = site
            if not (auth and addr_div and key == 0):
                raise Refused(
                    f'{cls} slot {slot}: auth={auth} addr_div={addr_div} key={key}, expected IA + addr'
                )
            if diversity != int(want[1], 16):
                raise Refused(f'{cls} slot {slot}: diversity {diversity:#06x}, manifest pins {want[1]}')
            got_sym = symbol_of.get(target, f'+{target:#x}')
            if got_sym != want[2]:
                raise Refused(f'{cls} slot {slot}: targets {got_sym}, manifest pins {want[2]}')
        size = _kc_instance_size(kc, raw, cls, info['bundle'])
        want_size = int(info['instance_size'], 16)
        if size != want_size:
            raise Refused(f'{cls}: instance size {size:#x}, manifest pins {want_size:#x}')
        checked_summary.append(f'{cls}({len(info["slots"])} slots, {size:#x})')
    return ', '.join(checked_summary) + f' match {Path(abi_path).name}'


# ----------------------------------------------------------------------- gate 2: compiled object vtable check
class MachObject:
    """Relocatable arm64/arm64e Mach-O object reader for vtable and import gates."""

    def __init__(self, data):
        if len(data) < 32:
            raise Refused('file too short to be a Mach-O object')
        magic, cpu, _sub, kind, count, _size, _flags, _r = struct.unpack_from('<8I', data, 0)
        if (magic, cpu, kind) != (0xfeedfacf, 0x0100000c, 1):
            raise Refused('not a relocatable arm64 Mach-O object')
        self.data = data
        self.sections = []
        self.symbols = []
        offset = 32
        for _ in range(count):
            cmd, length = struct.unpack_from('<II', data, offset)
            if cmd == 0x19:  # LC_SEGMENT_64
                nsects = struct.unpack_from('<I', data, offset + 64)[0]
                for index in range(nsects):
                    name, seg, addr, size, off, _align, reloff, nreloc = struct.unpack_from(
                        '<16s16s2Q4I', data, offset + 72 + index * 80
                    )
                    self.sections.append({
                        'name': name.split(b'\0')[0].decode('ascii', 'replace'),
                        'segment': seg.split(b'\0')[0].decode('ascii', 'replace'),
                        'addr': addr,
                        'size': size,
                        'offset': off,
                        'reloff': reloff,
                        'nreloc': nreloc,
                        'index': len(self.sections) + 1,
                    })
            elif cmd == 2:  # LC_SYMTAB
                symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', data, offset + 8)
                strings = bytes(data[stroff:stroff + strsize])
                for i in range(nsyms):
                    strx, type_, sect, _desc, value = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
                    end = strings.index(b'\0', strx)
                    self.symbols.append({
                        'name': strings[strx:end].decode('utf-8', 'replace'),
                        'type': type_,
                        'sect': sect,
                        'value': value,
                    })
            offset += length

    def symbol(self, name):
        for s in self.symbols:
            if s['name'] == name:
                return s
        return None

    def relocations(self, section):
        for i in range(section['nreloc']):
            address, word = struct.unpack_from('<II', self.data, section['reloff'] + i * 8)
            yield address, word & 0xffffff, (word >> 27) & 1, word >> 28


def object_vtable(obj, symbol_name, expected_slots):
    """Extract [(slot, target_symbol, auth, diversity, addr_div, key)] for symbol_name's vtable."""
    symbol = obj.symbol(symbol_name)
    if symbol is None or not symbol['sect']:
        raise Refused(f'object defines no {symbol_name}')
    section = obj.sections[symbol['sect'] - 1]
    start = symbol['value'] - section['addr'] + 8 * VTABLE_PREFIX_WORDS
    after = [
        s['value'] - section['addr']
        for s in obj.symbols
        if s['sect'] == symbol['sect'] and s['value'] > symbol['value'] and (s['type'] & 0x0e) == 0x0e
    ]
    end = min(after) if after else section['size']
    found = {}
    extra = []
    for address, symbolnum, extern, kind in obj.relocations(section):
        if not (start <= address < end) or (address - start) % 8:
            continue
        slot = (address - start) // 8
        if kind not in (ARM64_RELOC_UNSIGNED, ARM64_RELOC_AUTHENTICATED_POINTER):
            raise Refused(f'{symbol_name} slot {slot}: relocation kind {kind}, expected authenticated pointer')
        if not extern:
            raise Refused(f'{symbol_name} slot {slot}: non-external relocation (unnamed target)')
        word, = struct.unpack_from('<Q', obj.data, section['offset'] + address)
        target = obj.symbols[symbolnum]['name']
        if slot >= expected_slots:
            extra.append((slot, target))
            continue
        found[slot] = (
            target,
            kind == ARM64_RELOC_AUTHENTICATED_POINTER,
            (word >> 32) & 0xffff,
            bool((word >> 48) & 1),
            (word >> 49) & 3,
        )
    if extra:
        raise Refused(
            f'{symbol_name} has extra slot {extra[0][0]} ({extra[0][1]}): subclass adds a virtual method '
            f'beyond base\'s {expected_slots} slots'
        )
    missing = [s for s in range(expected_slots) if s not in found]
    if missing:
        raise Refused(
            f'{symbol_name}: {len(missing)} slot(s) missing relocation (first slot {missing[0]}): '
            f'vtable does not cover all {expected_slots} slots'
        )
    return [(s, *found[s]) for s in range(expected_slots)]


def check_object(abi, path, cls_name, data=None):
    """Verify compiled subclass vtable against the pinned 26C5035r manifest."""
    if cls_name not in SUBCLASS_CONTRACTS:
        raise Refused(f'unknown subclass {cls_name} (expected {", ".join(sorted(SUBCLASS_CONTRACTS))})')
    contract = SUBCLASS_CONTRACTS[cls_name]
    base_name = contract['base']
    base_info = abi['classes'][base_name]
    base_slots = base_info['slots']
    pure_slots = frozenset(base_info['pure_slot_indices'])
    required_overrides = contract['required_overrides']
    allowed_overrides = contract['allowed_overrides']
    structors = frozenset(STRUCTOR_SLOTS)

    vtable_sym = f'__ZTV{len(cls_name)}{cls_name}'
    mine = (f'__ZN{len(cls_name)}{cls_name}', f'__ZNK{len(cls_name)}{cls_name}')

    raw = bytearray(Path(path).read_bytes() if data is None else data)
    obj = MachObject(raw)
    rows = object_vtable(obj, vtable_sym, len(base_slots))

    implemented_pure = set()
    implemented_overrides = set()
    inherited = 0

    for slot, target, auth, diversity, addr_div, key in rows:
        want_target = base_slots[slot][2]
        want_div = int(base_slots[slot][1], 16)
        if not (auth and addr_div and key == 0):
            raise Refused(
                f'{cls_name} slot {slot} ({target}): auth={auth} addr_div={addr_div} key={key}, '
                f'expected IA + addr authenticated pointer'
            )
        if diversity != want_div:
            raise Refused(
                f'{cls_name} slot {slot} ({target}): PAC diversity {diversity:#06x}, '
                f'manifest pins {want_div:#06x} (mismatched declaration or __asm__ alias on virtual method)'
            )
        if target == '___cxa_pure_virtual':
            raise Refused(f'{cls_name} slot {slot}: unresolved pure virtual (___cxa_pure_virtual)')

        if target.startswith(mine):
            if slot in structors:
                continue
            if slot in pure_slots:
                implemented_pure.add(slot)
                continue
            if slot in allowed_overrides:
                implemented_overrides.add(slot)
                continue
            raise Refused(
                f'{cls_name} slot {slot} ({target}): unexpected override of inherited slot '
                f'(manifest expects {want_target}; allowed non-pure overrides: {sorted(allowed_overrides)})'
            )
        if slot in structors:
            raise Refused(f'{cls_name} slot {slot}: bound to {target}, expected {cls_name} structor')
        if slot in pure_slots:
            raise Refused(
                f'{cls_name} slot {slot}: pure slot bound to foreign symbol {target}, expected {cls_name} method'
            )
        if target != want_target:
            hint = ''
            if slot == 16 and target == '__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev':
                hint = ' (run llvm-objcopy --redefine-sym for slot 16 Dispatch(IORPC))'
            raise Refused(
                f'{cls_name} slot {slot}: bound to {target}, manifest pins {want_target}{hint}'
            )
        inherited += 1

    missing_pure = sorted(pure_slots - implemented_pure)
    if missing_pure:
        raise Refused(f'{cls_name}: unimplemented pure virtual slot(s): {missing_pure}')
    missing_req = sorted(required_overrides - implemented_overrides)
    if missing_req:
        raise Refused(f'{cls_name}: missing required override slot(s): {missing_req}')

    return (
        f'{cls_name}: {len(rows)} slots verified ({len(implemented_pure)} pure implemented, '
        f'{len(implemented_overrides)} behavioral overrides {sorted(implemented_overrides)}, '
        f'{inherited} inherited Apple targets, 100% IA+addr PAC diversity match)'
    )


# --------------------------------------------------------------------------- gate 3: external imports check
def parse_radio_exports(header_path=DEFAULT_RADIO_HEADER):
    """Extract exported C function symbols declared in PianoWifiRadio.h (prefixed with '_' for Mach-O)."""
    if not Path(header_path).is_file():
        return set()
    text = Path(header_path).read_text()
    names = set()
    for match in re.finditer(r'^\s*(?:int|void)\s+(piano_wifi_[a-z0-9_]+)\s*\(', text, re.M):
        names.add('_' + match.group(1))
    return names


def _read_macho_exports(path):
    """Read defined external symbol (name, value) pairs from a standalone Mach-O binary."""
    data = Path(path).read_bytes()
    magic, _cpu, _sub, _ft, ncmds, _szcmds, _flags, _res = struct.unpack_from('<IIIIIIII', data, 0)
    if magic != 0xFEEDFACF:
        raise Refused(f'{path}: not a 64-bit Mach-O binary')
    off = 32
    symoff = nsyms = stroff = strsize = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, off)
        if cmd == 0x2:  # LC_SYMTAB
            symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', data, off + 8)
            break
        off += cmdsize
    if not nsyms:
        raise Refused(f'{path}: missing LC_SYMTAB')
    strings = data[stroff:stroff + strsize]
    out = {}
    for i in range(nsyms):
        strx, kind, _sect, _desc, value = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
        if (kind & 0x1f) == 0x0f and not (kind & 0xe0):
            end = strings.find(b'\0', strx)
            name = strings[strx:end if end >= 0 else None].decode('utf-8', 'replace')
            out[name] = value
    return out


def check_imports(abi, kc_path, objects, libraries=(), radio_header=DEFAULT_RADIO_HEADER, kernel_path=None):
    """Verify every undefined external symbol resolves uniquely in KC.bin (+ kernel.macho) or PianoWifiRadio.h."""
    kc, _ = open_kernelcache(kc_path)
    exported = {}
    private = {}
    kernel_syms = _read_macho_exports(kernel_path) if kernel_path else None
    allowed = ({'com.apple.kernel'} | set(libraries)) if libraries else None
    for name in kc.entries:
        if allowed is not None and name not in allowed:
            continue
        if kernel_syms is not None and name == 'com.apple.kernel':
            for sym, value in kernel_syms.items():
                exported.setdefault(sym, []).append((value, name))
            continue
        for sym, kind, _sect, _desc, value in kc.symbols(kc.macho(name)):
            if (kind & 0x1f) == 0x0f and not (kind & 0xe0):
                exported.setdefault(sym, []).append((value, name))
            elif kind == 0x0e:
                private.setdefault(name, {})[sym] = value

    defined = set()
    wanted = set()
    for path in objects:
        obj = MachObject(bytearray(Path(path).read_bytes()))
        for s in obj.symbols:
            if (s['type'] & 0x0f) == 0x0f:
                defined.add(s['name'])
            elif (s['type'] & 0x0e) == 0 and (s['type'] & 1) and not s['value']:
                wanted.add(s['name'])

    radio_exports = parse_radio_exports(radio_header)
    pinned_linked = abi.get('linked_symbols', {})
    slot_va = {}
    for cls in KC_CHECK_CLASSES:
        for va_hex, _div, sym in abi['classes'][cls]['slots']:
            if sym != '___cxa_pure_virtual':
                slot_va.setdefault(sym, int(va_hex, 16))

    resolved_kc = 0
    resolved_radio = 0
    problems = []

    for sym in sorted(wanted - defined):
        if sym == '___cxa_pure_virtual':
            problems.append('___cxa_pure_virtual referenced (unresolved pure virtual method)')
            continue
        if sym in radio_exports:
            resolved_radio += 1
            continue
        hits = exported.get(sym, [])
        if not hits:
            priv_hits = [(private[lib][sym], lib) for lib in libraries if sym in private.get(lib, {})]
            hits = priv_hits
        if len(hits) != 1:
            problems.append(
                f'{sym} ({len(exported.get(sym, []))} exported in KC, '
                f'{len([lib for lib in libraries if sym in private.get(lib, {})])} local in libraries)'
            )
            continue
        va, bundle = hits[0]
        if bundle != 'com.apple.kernel':
            if sym in pinned_linked:
                want_va = int(pinned_linked[sym], 16)
                if va != want_va:
                    problems.append(f'{sym} resolves to {va:#x}, manifest pins {want_va:#x}')
                    continue
            if sym in slot_va and va != slot_va[sym]:
                problems.append(f'{sym} resolves to {va:#x}, manifest vtable pins {slot_va[sym]:#x}')
                continue
        resolved_kc += 1

    if problems:
        raise Refused('unresolved or mismatched imports: ' + '; '.join(problems))
    return f'{resolved_kc} KC imports + {resolved_radio} PianoWifi bridge imports resolve uniquely'


# ------------------------------------------------------------------------------------------------ self-test
def _build_synthetic_macho(vtable_sym, entries):
    """Build a minimal relocatable arm64e Mach-O object holding vtable_sym and its relocations."""
    names = [vtable_sym] + sorted({e[0] for e in entries.values()})
    strings = b'\0' + b'\0'.join(n.encode('utf-8') for n in names) + b'\0'
    offsets = {}
    at = 1
    for n in names:
        offsets[n] = at
        at += len(n) + 1
    words = 8 * (VTABLE_PREFIX_WORDS + max(entries) + 1)
    body = bytearray(words)
    relocs = bytearray()
    for slot, (symbol, diversity, addr_div, key, kind) in sorted(entries.items()):
        address = 8 * (VTABLE_PREFIX_WORDS + slot)
        word = (diversity << 32) | (int(addr_div) << 48) | (key << 49) | (1 << 63)
        struct.pack_into('<Q', body, address, word)
        reloc_word = names.index(symbol) | (1 << 24) | (3 << 25) | (1 << 27) | (kind << 28)
        relocs += struct.pack('<II', address, reloc_word)

    commands = 72 + 80 + 24  # LC_SEGMENT_64 (1 section) + LC_SYMTAB
    sect_off = 32 + commands
    reloc_off = sect_off + len(body)
    symtab_off = reloc_off + len(relocs)
    symbols = bytearray()
    for i, n in enumerate(names):
        type_, sect, value = (0x0f, 1, 0) if i == 0 else (0x01, 0, 0)
        symbols += struct.pack('<IBBHQ', offsets[n], type_, sect, 0, value)
    string_off = symtab_off + len(symbols)

    data = bytearray()
    data += struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 1, 2, commands, 0, 0)
    data += struct.pack('<II16s4Q4I', 0x19, 72 + 80, b'', 0, words, sect_off, len(body), 0, 0, 1, 0)
    data += struct.pack(
        '<16s16s2Q4I4I', b'__const', b'__DATA_CONST', 0, len(body), sect_off, 3,
        reloc_off, len(relocs) // 8, 0, 0, 0, 0
    )
    data += struct.pack('<6I', 2, 24, symtab_off, len(names), string_off, len(strings))
    assert len(data) == sect_off
    data += body + relocs + symbols + strings
    return data


def _good_entries(abi, cls_name):
    contract = SUBCLASS_CONTRACTS[cls_name]
    base_info = abi['classes'][contract['base']]
    base_slots = base_info['slots']
    pure = frozenset(base_info['pure_slot_indices'])
    req = contract['required_overrides']
    structor_map = {
        0: f'__ZN{len(cls_name)}{cls_name}D1Ev',
        1: f'__ZN{len(cls_name)}{cls_name}D0Ev',
        7: f'__ZNK{len(cls_name)}{cls_name}12getMetaClassEv',
    }
    entries = {}
    for slot, (_va, div_hex, sym) in enumerate(base_slots):
        div = int(div_hex, 16)
        if slot in structor_map:
            target = structor_map[slot]
        elif slot in pure or slot in req:
            target = f'__ZN{len(cls_name)}{cls_name}4implEv'
        else:
            target = sym
        entries[slot] = (target, div, True, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
    return entries


def self_test(abi):
    """Offline synthetic regression test proving every ABI gate catches drift."""
    problems = []
    refused_count = 0

    for cls_name in ('PianoAirLinkController', 'PianoAirLinkInterface', 'PianoAirLinkInfra'):
        contract = SUBCLASS_CONTRACTS[cls_name]
        base_info = abi['classes'][contract['base']]
        nslots = len(base_info['slots'])
        vtable_sym = f'__ZTV{len(cls_name)}{cls_name}'
        good = _good_entries(abi, cls_name)

        try:
            check_object(abi, None, cls_name, data=_build_synthetic_macho(vtable_sym, good))
        except Refused as exc:
            problems.append(f'{cls_name}: refused valid synthetic vtable: {exc}')

        sample_pure = base_info['pure_slot_indices'][0]
        sample_inherited = 402 if cls_name == 'PianoAirLinkController' else 480
        cases = {}

        # 1. Wrong PAC diversity
        bad = dict(good)
        bad[sample_pure] = (bad[sample_pure][0], bad[sample_pure][1] ^ 1, True, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
        cases['wrong PAC diversity'] = bad

        # 2. Extra virtual method appended beyond base slot count
        bad = dict(good)
        bad[nslots] = (f'__ZN{len(cls_name)}{cls_name}5extraEv', 0x1234, True, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
        cases['extra virtual method'] = bad

        # 3. Missing slot relocation
        bad = dict(good)
        del bad[200]
        cases['missing slot relocation'] = bad

        # 4. Pure-virtual residue
        bad = dict(good)
        bad[sample_pure] = ('___cxa_pure_virtual', bad[sample_pure][1], True, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
        cases['pure-virtual residue'] = bad

        # 5. Stolen / unexpected slot override
        bad = dict(good)
        bad[sample_inherited] = (
            f'__ZN{len(cls_name)}{cls_name}6stolenEv',
            bad[sample_inherited][1], True, 0, ARM64_RELOC_AUTHENTICATED_POINTER,
        )
        cases['unexpected slot override'] = bad

        # 6. Wrong PAC key
        bad = dict(good)
        bad[sample_pure] = (bad[sample_pure][0], bad[sample_pure][1], True, 1, ARM64_RELOC_AUTHENTICATED_POINTER)
        cases['wrong PAC key'] = bad

        # 7. Missing address diversification
        bad = dict(good)
        bad[sample_pure] = (bad[sample_pure][0], bad[sample_pure][1], False, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
        cases['non-address-diversified pointer'] = bad

        # 8. Unsigned relocation
        bad = dict(good)
        bad[sample_pure] = (bad[sample_pure][0], bad[sample_pure][1], True, 0, ARM64_RELOC_UNSIGNED)
        cases['unsigned relocation'] = bad

        # 9. Un-rebound slot 16 (_RESERVEDOSMetaClassBase3 instead of Dispatch(IORPC))
        bad = dict(good)
        bad[16] = ('__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev', bad[16][1], True, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
        cases['un-rebound slot 16'] = bad

        # 10. Parent destructor left in slot 1
        bad = dict(good)
        bad[1] = (base_info['slots'][1][2], bad[1][1], True, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
        cases['parent deleting destructor in slot 1'] = bad

        # 11. Missing required overrides (e.g. enable/disable/configureIfnet, getLogPipes 429, getBSDInterface 293, getAssocState 439)
        req_slots = (272, 273, 492) if cls_name == 'PianoAirLinkInterface' else ((293, 439) if cls_name == 'PianoAirLinkInfra' else (429,))
        for req_slot in req_slots:
            bad = dict(good)
            bad[req_slot] = (base_info['slots'][req_slot][2], bad[req_slot][1], True, 0, ARM64_RELOC_AUTHENTICATED_POINTER)
            cases[f'missing required override slot {req_slot}'] = bad

        for label, entries in cases.items():
            try:
                check_object(abi, None, cls_name, data=_build_synthetic_macho(vtable_sym, entries))
                problems.append(f'{cls_name}: accepted {label}')
            except Refused:
                refused_count += 1

    # 12. Changed KC SHA-256 must be refused
    with tempfile.NamedTemporaryFile(suffix='.bin') as tmp:
        tmp.write(b'not the pinned 26C5035r kernel collection')
        tmp.flush()
        try:
            check_kc(abi, tmp.name)
            problems.append('check-kc: accepted a collection with wrong SHA-256')
        except Refused:
            refused_count += 1

    # 13. Header generation sanity check
    with tempfile.TemporaryDirectory() as tmpdir:
        ctrl_h, awdl_h, infra_h = write_headers(abi, tmpdir)
        ctrl_txt = ctrl_h.read_text()
        awdl_txt = awdl_h.read_text()
        infra_txt = infra_h.read_text()
        if 'static_assert(sizeof(IO80211Controller) == 296' not in ctrl_txt:
            problems.append('header: missing IO80211Controller size static_assert')
        if 'static_assert(sizeof(IO80211AWDLProtocol) == 304' not in awdl_txt:
            problems.append('header: missing IO80211AWDLProtocol size static_assert')
        if 'static_assert(sizeof(IO80211InfraProtocol) == 304' not in infra_txt:
            problems.append('header: missing IO80211InfraProtocol size static_assert')
        for cls_name, decl in (
            ('IO80211VirtualInterface', 'virtual void configureIfnet();'),
            ('IO80211SkywalkInterface', 'virtual IOReturn enable(unsigned int) override;'),
            ('IO80211SkywalkInterface', 'virtual IOReturn disable(unsigned int) override;'),
            ('IO80211VirtualInterface', 'virtual IOReturn enable(unsigned int) override;'),
        ):
            m = re.search(rf'class {cls_name} :.*?\n\}};', awdl_txt, re.S)
            pub, acc = set(), 'private'
            for s in (ln.strip() for ln in (m.group(0).splitlines() if m else ())):
                if s in ('public:', 'private:', 'protected:'):
                    acc = s[:-1]
                elif acc == 'public':
                    pub.add(s)
            if decl not in pub:
                problems.append(f'header: {cls_name} missing public {decl}')
        if '__asm__' in ctrl_txt or '__asm__' in awdl_txt or '__asm__' in infra_txt:
            problems.append('header: forbidden __asm__ alias found in generated virtual class header')

    # 14. Multi-segment va_for_offset() with VA gaps and check_imports() bundle/N_PEXT enforcement
    fake_kc = FilesetKernelcache.__new__(FilesetKernelcache)
    fake_kc.base = 0xfffffe0007000000
    fake_kc.segments = [
        {'name': '__TEXT', 'va': 0xfffffe0007000000, 'size': 0x4000, 'fileoff': 0x0, 'filesize': 0x4000},
        {'name': '__DATA_CONST', 'va': 0xfffffe0008000000, 'size': 0x4000, 'fileoff': 0x4000, 'filesize': 0x4000},
    ]
    if fake_kc.va_for_offset(0x4120) != 0xfffffe0008000120:
        problems.append('va_for_offset: failed to map offset across non-contiguous segment VA gap')

    def _build_synthetic_bundle_macho(sym_defs, base_off):
        str_blob = b'\0'
        nlist = bytearray()
        for sym_name, sym_type, sym_val in sym_defs:
            strx = len(str_blob)
            str_blob += sym_name.encode('utf-8') + b'\0'
            nlist += struct.pack('<IBBHQ', strx, sym_type, 1, 0, sym_val)
        symoff = base_off + 32 + 24
        stroff = symoff + len(nlist)
        lc = struct.pack('<IIIIII', 0x2, 24, symoff, len(sym_defs), stroff, len(str_blob))
        hdr = struct.pack('<IIIIIIII', 0xFEEDFACF, 0x0100000C, 2, 0xB, 1, len(lc), 0, 0)
        return hdr + lc + bytes(nlist) + str_blob

    def _build_synthetic_fileset(bundles):
        cmds = bytearray()
        blobs = []
        cursor = 4096
        for bname, sym_defs in bundles:
            bdata = _build_synthetic_bundle_macho(sym_defs, cursor)
            bpad = (len(bdata) + 7) & ~7
            name_bytes = bname.encode('utf-8') + b'\0'
            cmdsize = (32 + len(name_bytes) + 7) & ~7
            cmds += struct.pack('<IIQQII', 0x80000035, cmdsize, 0xfffffe0007000000 + cursor, cursor, 32, 0)
            cmds += name_bytes.ljust(cmdsize - 32, b'\0')
            blobs.append((cursor, bdata))
            cursor += bpad
        text_seg = struct.pack('<II16sQQQQIIII', 0x19, 72, b'__TEXT'.ljust(16, b'\0'),
                               0xfffffe0007000000, cursor, 0, cursor, 5, 5, 0, 0)
        all_cmds = text_seg + bytes(cmds)
        hdr = struct.pack('<IIIIIIII', 0xFEEDFACF, 0x0100000C, 2, 0xC, len(bundles) + 1, len(all_cmds), 0, 0)
        buf = bytearray(cursor)
        buf[0:len(hdr)] = hdr
        buf[len(hdr):len(hdr) + len(all_cmds)] = all_cmds
        for off, bdata in blobs:
            buf[off:off + len(bdata)] = bdata
        return bytes(buf)

    def _build_undef_obj(undef_sym):
        return _build_synthetic_macho('__ZTV10DummyClass', {0: (undef_sym, 0, True, 0, 11)})

    with tempfile.TemporaryDirectory() as tmpdir:
        tmp = Path(tmpdir)
        syn_kc = tmp / 'syn_kc.bin'
        syn_kc.write_bytes(_build_synthetic_fileset([
            ('com.apple.kernel', [('_kern_ok', 0x0f, 0xfffffe0007001000)]),
            ('com.apple.iokit.IOSkywalkFamily', [
                ('_allowed_ext', 0x0f, 0xfffffe0007002000),
                ('_pext_hidden', 0x1f, 0xfffffe0007002010),  # N_PEXT | N_SECT | N_EXT: must be refused
                ('_pext_local', 0x1e, 0xfffffe0007002020),   # N_PEXT | N_SECT (no N_EXT): must be refused
            ]),
            ('com.apple.driver.UndeclaredKext', [
                ('_undeclared_sym', 0x0f, 0xfffffe0007003000),
            ]),
        ]))
        ok_obj = tmp / 'ok.o'
        ok_obj.write_bytes(_build_undef_obj('_allowed_ext'))
        try:
            check_imports(abi, syn_kc, [ok_obj], libraries=['com.apple.iokit.IOSkywalkFamily'])
        except Refused as exc:
            problems.append(f'check-imports: refused valid declared-library export: {exc}')

        for bad_sym, label in [('_undeclared_sym', 'undeclared KC bundle export'),
                               ('_pext_hidden', 'N_PEXT|N_EXT private-external symbol'),
                               ('_pext_local', 'N_PEXT local private-external symbol')]:
            bad_obj = tmp / f'{bad_sym}.o'
            bad_obj.write_bytes(_build_undef_obj(bad_sym))
            try:
                check_imports(abi, syn_kc, [bad_obj], libraries=['com.apple.iokit.IOSkywalkFamily'])
                problems.append(f'check-imports: accepted {label} ({bad_sym})')
            except Refused:
                refused_count += 1

    if problems:
        raise Refused('AWDL ABI gate self-test FAILED: ' + '; '.join(problems))
    return (
        f'AWDL ABI gate self-test PASS: accepted valid PianoAirLinkController (471), '
        f'PianoAirLinkInterface (585) & PianoAirLinkInfra (690), refused {refused_count} drifted cases, generated headers clean'
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=('header', 'check-kc', 'check-object', 'check-imports', 'self-test', 'show'))
    parser.add_argument('paths', nargs='*')
    parser.add_argument('--abi', type=Path, default=DEFAULT_ABI)
    parser.add_argument('--out', type=Path, help='header: output directory')
    parser.add_argument('--class', dest='cls_name',
                        help='check-object: PianoAirLinkController, PianoAirLinkInterface, or PianoAirLinkInfra')
    parser.add_argument('--objects', type=Path, nargs='*', default=(), help='check-imports: compiled .o files')
    parser.add_argument('--descriptor', type=Path, help='check-imports: PianoAirLink.json descriptor')
    parser.add_argument('--kernel', type=Path, help='check-imports: replacement kernel.macho for com.apple.kernel')
    parser.add_argument('--radio-header', type=Path, default=DEFAULT_RADIO_HEADER, help='check-imports: PianoWifiRadio.h')
    args = parser.parse_args()

    try:
        abi = load_abi(args.abi)
        if args.command == 'header':
            if not args.out:
                sys.exit('header requires --out DIR')
            ctrl_h, awdl_h, infra_h = write_headers(abi, args.out)
            print(f'AWDL ABI: wrote {ctrl_h}, {awdl_h}, and {infra_h}')
        elif args.command == 'check-kc':
            if len(args.paths) != 1:
                sys.exit('check-kc requires KC.bin')
            print(f'AWDL ABI: {Path(args.paths[0]).name}: {check_kc(abi, args.paths[0], args.abi)}')
        elif args.command == 'check-object':
            if len(args.paths) != 1 or not args.cls_name:
                sys.exit('check-object requires --class NAME OBJECT.o')
            print(f'AWDL ABI: {Path(args.paths[0]).name}: {check_object(abi, args.paths[0], args.cls_name)}')
        elif args.command == 'check-imports':
            if not args.paths:
                sys.exit('check-imports requires KC.bin OBJ1.o [OBJ2.o ...]')
            kc_path = args.paths[0]
            objs = list(args.objects) + [Path(p) for p in args.paths[1:]]
            if not objs:
                sys.exit('check-imports requires at least one OBJECT.o')
            libraries = []
            if args.descriptor:
                libraries = [
                    lib for lib in json.loads(args.descriptor.read_text()).get('libraries', {})
                    if not lib.startswith('com.apple.kpi.')
                ]
            print(
                f'AWDL ABI: {Path(kc_path).name}: '
                f'{check_imports(abi, kc_path, objs, libraries=libraries, radio_header=args.radio_header, kernel_path=args.kernel)}'
            )
        elif args.command == 'self-test':
            print(self_test(abi))
        else:
            p = abi['provenance']
            print(f'PianoAirLink ABI ({p["build"]} / {p["target"]})')
            print(f'  kernelcache: {p["kernelcache"]}')
            print(f'  sha256:      {p["kernelcache_sha256"]}')
            for cls in KC_CHECK_CLASSES:
                info = abi['classes'][cls]
                print(
                    f'  {cls:26s} size={info["instance_size"]} ({int(info["instance_size"], 16)})  '
                    f'slots={len(info["slots"])} (base {info["base_slots"]})  pure={info["pure_count"]}'
                )
    except Refused as exc:
        sys.exit(f'AWDL ABI gate: {exc}')


if __name__ == '__main__':
    main()
