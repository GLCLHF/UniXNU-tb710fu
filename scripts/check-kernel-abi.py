#!/usr/bin/env python3
"""Compare every kernel ABI value of one macOS build with its decompressed kernel collection.

    check-kernel-abi.py KERNELCACHE [--os-profile macos-27.3.1-26C91] [--framework UniXNU]

Reads the Mach-O fileset, its symbol tables and its chained fixups directly; shares no code with
XnuPrelink or with the generator of the fixtures. Prints the number of entries checked per file.
"""
import argparse
import bisect
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import struct
import tomllib

import os_build

DEVICE = Path(__file__).resolve().parents[1]
GRAPHICS, SURFACE = 'com.apple.iokit.IOMobileGraphicsFamily', 'com.apple.iokit.IOSurface'
NETWORK, USB = 'com.apple.iokit.IONetworkingFamily', 'com.apple.iokit.IOUSBHostFamily'
AMFI, FAIRPLAY = 'com.apple.driver.AppleMobileFileIntegrity', 'com.apple.driver.FairPlayIOKit'
# Pure slots whose fixture diversity is the declaration's, not the family entry's.
PURE_DECLARED = {318, 320, 361, 362}
LEGACY = '__ZN25IOMobileFramebufferLegacy'
ALIASES = {
    '_native_legacy_surface_descriptor': '__ZNK9IOSurface19getMemoryDescriptorEv',
    '_native_legacy_surface_width': '__ZNK9IOSurface8getWidthEv',
    '_native_legacy_surface_height': '__ZNK9IOSurface9getHeightEv',
    '_native_legacy_surface_stride': '__ZNK9IOSurface14getBytesPerRowEv',
    '_native_legacy_surface_format': '__ZNK9IOSurface14getPixelFormatEv',
    '_native_legacy_surface_planes': '__ZNK9IOSurface13getPlaneCountEv',
    '_native_legacy_surface_create': '__ZN13IOSurfaceRoot13createSurfaceEP4taskP12OSDictionary',
    '_native_legacy_surface_allocate': '__ZN9IOSurface8allocateEv',
    '_native_legacy_vsync_notify': LEGACY + '26swap_notify_dispatch_gatedEyyy',
    '_native_legacy_set_refresh_properties': LEGACY + '27setDisplayRefreshPropertiesEv',
    '_native_legacy_swap_info_dispatch': LEGACY + '31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE',
    '_native_legacy_hotplug_notify': LEGACY + '14hotPlug_notifyEy',
    '_native_legacy_ioav_timing': '__ZN22IOAVVideoTimingElement8withDataE',
    '_native_legacy_ioav_timing_colors': '__ZN22IOAVVideoTimingElement16setColorElementsE',
    '_native_legacy_ioav_color': '__ZN21IOAVVideoColorElement16withCapabilitiesE',
}


class Collection:
    def __init__(self, path):
        self.data = path.read_bytes()
        self.sha256 = hashlib.sha256(self.data).hexdigest()
        entries, self.segments, fixups = {}, [], None
        for command, at in self.commands(0):
            if command == 0x80000035:
                _, offset, name = struct.unpack_from('<QQI', self.data, at + 8)
                entries[self.string(at + name)] = offset
            elif command == 0x19:
                self.segments.append(struct.unpack_from('<4Q', self.data, at + 24))
            elif command == 0x80000034:
                fixups = struct.unpack_from('<I', self.data, at + 8)[0]
        self.base = min(s[0] for s in self.segments if s[1])
        self.symbols, self.names, self.ranges = {}, {}, []
        for entry, offset in entries.items():
            table = self.symbols.setdefault(entry, {})
            for command, at in self.commands(offset):
                if command == 0x19:
                    va, size = struct.unpack_from('<QQ', self.data, at + 24)
                    if size and self.data[at + 8:at + 24].rstrip(b'\0') != b'__LINKEDIT':
                        self.ranges.append((va, va + size, entry))
                elif command == 0x2:
                    symoff, count, stroff, _ = struct.unpack_from('<4I', self.data, at + 8)
                    for index in range(count):
                        string, kind, _, _, value = struct.unpack_from('<IBBHQ', self.data, symoff + 16 * index)
                        if not kind & 0xe0 and kind & 0x0e == 0x0e:
                            name = self.string(stroff + string)
                            table.setdefault(name, set()).add(value)
                            self.names.setdefault(value, set()).add(name)
        self.ranges.sort()
        self.fixups = dict(self.chains(fixups))

    def commands(self, header):
        at = header + 32
        for _ in range(struct.unpack_from('<I', self.data, header + 16)[0]):
            command, size = struct.unpack_from('<II', self.data, at)
            yield command, at
            at += size

    def string(self, at):
        return self.data[at:self.data.index(b'\0', at)].decode()

    def read(self, address, length):
        for va, _, offset, size in self.segments:
            if va <= address and address + length <= va + size:
                return self.data[offset + address - va:offset + address - va + length]
        raise SystemExit(f'{address:#x} is not in the collection')

    def chains(self, at):
        starts = at + struct.unpack_from('<I', self.data, at + 4)[0]
        for index in range(struct.unpack_from('<I', self.data, starts)[0]):
            relative = struct.unpack_from('<I', self.data, starts + 4 + 4 * index)[0]
            if not relative:
                continue
            _, page, fmt, segment, _, count = struct.unpack_from('<IHHQIH', self.data, starts + relative)
            assert fmt == 8, 'expected DYLD_CHAINED_PTR_64_KERNEL_CACHE'
            for number, first in enumerate(struct.unpack_from(f'<{count}H', self.data, starts + relative + 22)):
                site = self.base + segment + number * page + first
                while first != 0xffff:
                    word = struct.unpack('<Q', self.read(site, 8))[0]
                    yield site, (self.base + (word & 0x3fffffff), word >> 63, (word >> 32) & 0xffff)
                    step = (word >> 51) & 0xfff
                    if not step:
                        break
                    site += 4 * step

    def one(self, entry, name):
        """Address of a symbol; a name ending in 'E' may be a unique prefix of the mangled name."""
        found = self.symbols[entry].get(name)
        if not found:
            found = set().union(*(v for n, v in self.symbols[entry].items()
                                  if n.startswith(name) and '.' not in n and 'block_invoke' not in n))
        assert len(found) == 1, f'{entry}: {name} has {len(found)} addresses'
        return next(iter(found))

    def owner(self, address):
        index = bisect.bisect_right(self.ranges, (address, float('inf'), '')) - 1
        return self.ranges[index][2] if index >= 0 and address < self.ranges[index][1] else None

    def vtable(self, entry, name):
        start, slots = self.one(entry, f'__ZTV{len(name)}{name}') + 16, []
        while True:
            site = start + 8 * len(slots)
            pointer = self.fixups.get(site)
            if not pointer or not pointer[1] or slots and site in self.names:
                return start, slots
            slots.append((pointer[0], pointer[2]))

    def instance_size(self, entry, name):
        code = self.read(self.one(entry, f'__ZN{len(name)}{name}9MetaClassC2Ev'), 128)
        return next((w >> 5) & 0xffff for (w,) in struct.iter_unpack('<I', code) if w & 0xffe0001f == 0x52800003)


def check(kc, profile, framework):
    counts = Counter()
    pure = kc.one('com.apple.kernel', '___cxa_pure_virtual')

    def equal(label, want, got, what):
        assert want == got, f'{label}: {what}: fixture {want}, collection {got}'
        counts[label] += 1

    def table(label, entry, name, vtable, slots, size, declared=()):
        start, live = kc.vtable(entry, name)
        equal(label, int(vtable, 16), start, f'{name} vtable')
        equal(label, int(size, 16), kc.instance_size(entry, name), f'{name} instance size')
        assert len(slots) == len(live), f'{name}: {len(slots)} slots, collection has {len(live)}'
        for index, ((target, diversity), (address, signed)) in enumerate(zip(slots, live)):
            equal(label, int(target, 16), address, f'{name} slot {index} target')
            if index in declared:
                assert address == pure, f'{name} slot {index} is not a pure slot'
            else:
                assert int(diversity, 16) == signed, f'{name} slot {index} diversity'

    def diversities(label, path, marker, entry, name):
        text = (DEVICE / path).read_text()
        body = text[text.index(marker):]
        body = body[body.index('{'):body.index('}')]
        live = [diversity for _, diversity in kc.vtable(entry, name)[1]]
        ours = [int(value, 16) for value in re.findall(r'0x[0-9a-fA-F]+', body)]
        assert ours == live, f'{path}: diversity table differs'
        counts[label] += len(ours)

    abi = os_build.fixture('kernel-abi', DEVICE, profile)
    for name, entry in abi['symbols'].items():
        equal('kernel-abi', int(entry['address'], 16), kc.one(entry['entry'], entry['symbol']), name)

    legacy = os_build.fixture('legacy-display', DEVICE, profile)
    table('legacy-display', GRAPHICS, 'IOMobileFramebufferLegacy', legacy['vtable'], legacy['slots'],
          legacy['instance_size'], PURE_DECLARED)
    for name, address in legacy['bindings'].items():
        symbol = ALIASES.get(name, name)
        entry = SURFACE if 'surface' in name else 'com.apple.iokit.IOAVFamily' if 'ioav' in name else GRAPHICS
        equal('legacy-display', int(address, 16), kc.one(entry, symbol), name)
    for address, code in legacy['checks']:
        equal('legacy-display', code, kc.read(int(address, 16), 12).hex(), f'stub {address}')

    ether = os_build.fixture('net-ether', DEVICE, profile)
    table('net-ether', NETWORK, 'IOEthernetController', ether['vtable'], ether['slots'], ether['instance_size'])
    table('net-ether', NETWORK, 'IOEthernetInterface', ether['interface_vtable'], ether['interface_slots'],
          ether['interface_instance_size'])
    for name, address in ether['bindings'].items():
        equal('net-ether', int(address, 16), kc.one(NETWORK, name), name)

    uvc = os_build.fixture('usb-uvc', DEVICE, profile)
    for part in (uvc['controller'], uvc['port']):
        table('usb-uvc', USB, part['class'], part['vtable'], part['slots'], part['instance_size'])
        assert part['pure_slots'] == [i for i, (t, _) in enumerate(part['slots']) if int(t, 16) == pure]
        for name, address in part['bindings'].items():
            equal('usb-uvc', int(address, 16), kc.one(USB, name), name)
    for name, address in uvc['helpers'].items():
        equal('usb-uvc', int(address, 16), kc.one(USB, name), name)

    diversities('hid-slots', 'package/Tb710fuInput/Tb710fuInputHidSlots.h', 'tb710fu_hid_slot_diversity[',
                'com.apple.iokit.IOHIDFamily', 'IOHIDDevice')
    equal('hid-slots', 0xd0, kc.instance_size('com.apple.iokit.IOHIDFamily', 'IOHIDDevice'), 'IOHIDDevice size')
    diversities('otg-abi', 'package/Tb710fuOtg/Tb710fuOtgAbi.h', 'kXhciSlotDiversity[',
                'com.apple.driver.usb.AppleUSBXHCI', 'AppleUSBXHCI')
    equal('otg-abi', 0xf88, kc.instance_size('com.apple.driver.usb.AppleUSBXHCI', 'AppleUSBXHCI'), 'AppleUSBXHCI size')
    diversities('watchdog', 'package/Tb710fuWatchdog.cpp', 'kWatchdogVtableDiversity[',
                'com.apple.driver.AppleARMWatchdogTimer', 'IOWatchdog')
    equal('aes', 0x120, kc.instance_size('com.apple.iokit.IOCryptoAcceleratorFamily', 'IOAESAccelerator'),
          'IOAESAccelerator size')

    build = os_build.build_of(profile)
    data = DEVICE / f'scripts/data/ioaccelerator-base-abi-{build}.json'
    if not data.is_file() and framework:
        data = framework / f'scripts/data/ioaccelerator-base-abi-{build}.json'
    if data.is_file():
        plan, family = json.loads(data.read_text()), 'com.apple.iokit.IOGraphicsFamily'
        equal('ioaccelerator', plan['kernelcache_sha256'], kc.sha256, 'kernelcache')
        for value, symbol in ((plan['metaclass'], '10gMetaClassE'), (plan['nondeleting_destructor'], 'D2Ev'),
                              (plan['protected_compatible_constructor_aliases'][0], 'C2EPK11OSMetaClass')):
            equal('ioaccelerator', int(value, 16), kc.one(family, '__ZN13IOAccelerator' + symbol), symbol)
        equal('ioaccelerator', plan['instance_bytes'], kc.instance_size(family, 'IOAccelerator'), 'size')
        live, service = kc.vtable(family, 'IOAccelerator')[1], kc.vtable('com.apple.kernel', 'IOService')[1]
        equal('ioaccelerator', plan['virtual_entries'], len(live), 'slots')
        assert [d for _, d in live] == [d for _, d in service], 'IOAccelerator diversities'
        equal('ioaccelerator', sorted(plan['metadata_overrides'] + plan['libkern_entries']),
              [i for i, (a, b) in enumerate(zip(live, service)) if a[0] != b[0]], 'overrides')

    data = DEVICE / f'scripts/data/fileset-{build}-symbols.json'
    if data.is_file():
        record = json.loads(data.read_text())
        equal('fileset-symbols', record['inputs']['kernelcache_sha256'], kc.sha256, 'kernelcache')
        expected = {(AMFI, '_PAGE_SHIFT_CONST', 0): '_unixnu_kernel_stack_shift',
                    (FAIRPLAY, '_ipc_kernel_map', 4): '_ipc_kernel_map', (FAIRPLAY, '_kernel_map', 4): '_kernel_map'}
        ours = {int(s['site'], 16): (s['native_symbol'], s.get('addend', 0)) for s in record['sites']}
        live = {}
        for (owner, name, addend), native in expected.items():
            target = kc.one('com.apple.kernel', name) + addend
            live.update({site: (native, addend) for site, (address, _, _) in kc.fixups.items()
                         if address == target and kc.owner(site) == owner})
        assert ours == live, f'fileset sites {ours}, collection {live}'
        counts['fileset-symbols'] += len(ours)

    for root in filter(None, (DEVICE, framework)):
        path = root / 'profiles/os' / profile / 'profile.toml'
        if path.is_file():
            prelink = tomllib.loads(path.read_text(encoding='utf-8'))['kernel']['prelink']
            equal('os-profile', prelink['kernelcache_sha256'], kc.sha256, 'kernelcache')
            equal('os-profile', prelink['early_security_init'],
                  f'{AMFI}={kc.one(AMFI, "_amfi_register_mac_policy"):#x}', 'early_security_init')
            break
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kernelcache', type=Path)
    parser.add_argument('--os-profile')
    parser.add_argument('--framework', type=Path, help='UniXNU checkout with the data of builds it ships')
    args = parser.parse_args()
    profile = args.os_profile or os_build.selected(DEVICE)
    kc = Collection(args.kernelcache)
    assert kc.sha256 == os_build.load_lock(DEVICE, profile)['kernelcache_sha256'], 'not the pinned kernelcache'
    counts = check(kc, profile, args.framework)
    print(json.dumps({'os_profile': profile, 'kernelcache_sha256': kc.sha256, 'entries_checked': dict(counts),
                      'total': sum(counts.values())}, indent=2))


if __name__ == '__main__':
    main()
