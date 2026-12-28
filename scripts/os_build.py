#!/usr/bin/env python3
"""Resolve everything that depends on the selected macOS build.

board.toml [board] os_profile is the only selector. upstream.lock.json [builds] holds the
pins of each supported build and scripts/*-<build>.json its kernel ABI data. A profile the
pinned framework does not ship lives in profiles/os/<name> and is copied into the checkout.
"""
import argparse
import json
from pathlib import Path
import shutil
import tomllib

ROOT = Path(__file__).resolve().parents[1]
# The one placeholder for values that need the decrypted system images.
PENDING = 'PENDING-26C91-SYSTEM-IMAGE'
MARKER = '.tb710fu-device-profile'


def selected(device=ROOT):
    return tomllib.loads((Path(device) / 'board.toml').read_text(encoding='utf-8'))['board']['os_profile']


def build_of(profile):
    return profile.rsplit('-', 1)[1]


def load_lock(device=ROOT, profile=None):
    """upstream.lock.json with os_profile, build and the pins of that build at the top level."""
    lock = json.loads((Path(device) / 'upstream.lock.json').read_text(encoding='utf-8'))
    profile = profile or selected(device)
    if profile not in lock['builds']:
        raise SystemExit(f'{profile}: no pins in upstream.lock.json [builds] ({", ".join(lock["builds"])})')
    return {**lock, 'os_profile': profile, 'build': build_of(profile), **lock['builds'][profile]}


def fixture_path(stem, device=ROOT, profile=None):
    return Path(device) / 'scripts' / f'{stem}-{build_of(profile or selected(device))}.json'


def fixture(stem, device=ROOT, profile=None):
    """ABI data of the build; refuses data taken from another kernelcache."""
    path = fixture_path(stem, device, profile)
    if not path.is_file():
        raise SystemExit(f'Missing ABI fixture: {path}')
    data = json.loads(path.read_text())
    pinned = data.get('kernelcache_sha256') or data['inputs']['kernelcache_sha256']
    if pinned != load_lock(device, profile)['kernelcache_sha256']:
        raise SystemExit(f'{path.name}: kernelcache_sha256 differs from upstream.lock.json')
    return data


def kernel_abi_header(device=ROOT, profile=None):
    abi = fixture('kernel-abi', device, profile)
    address = {name: int(entry['address'], 16) for name, entry in abi['symbols'].items()}
    # Address point of the vtable relative to the metaclass; both move with the collection.
    delta = address['XHCI_VTABLE'] + 16 - address['XHCI_METACLASS']
    lines = [f'// Generated from scripts/kernel-abi-{abi["build"]}.json by scripts/os_build.py. Do not edit.',
             '#pragma once', f'#define TB710FU_KC_SLIDE {int(abi["collection_slide"], 16):#x}ull']
    lines += [f'#define TB710FU_KC_{name} {value:#x}ull /* {abi["symbols"][name]["symbol"]} */'
              for name, value in address.items()]
    lines.append(f'#define TB710FU_KC_XHCI_VTABLE_DELTA ({delta}ll)')
    return '\n'.join(lines) + '\n'


def write_kernel_abi(output, device=ROOT, profile=None):
    path = Path(output) / 'Tb710fuKernelAbi.h'
    path.write_text(kernel_abi_header(device, profile))
    return path


def pending_values(value, prefix=''):
    if isinstance(value, dict):
        return [hit for key, child in value.items() for hit in pending_values(child, f'{prefix}{key}.')]
    return [prefix[:-1]] if value == PENDING else []


def require_images(device=ROOT, profile=None):
    """Stop when the OS profile still has values that come from the system images.

    root_image_bytes and root_policies_sha256 in upstream.lock.json are results of later steps
    and are checked where they are used.
    """
    profile = profile or selected(device)
    path = Path(device) / 'profiles/os' / profile / 'profile.toml'
    pending = pending_values(tomllib.loads(path.read_text(encoding='utf-8'))) if path.is_file() else []
    if pending:
        raise SystemExit(f'{path}: {PENDING} is still set. Fill in the volume UUIDs and image '
                         'digests of the decrypted system images first:\n  ' + '\n  '.join(pending))


def install_profile(framework, device=ROOT, allow_pending=False):
    """Copy a device-owned OS profile into the framework checkout; its HEAD does not change."""
    profile = selected(device)
    if not allow_pending:
        require_images(device, profile)
    source = Path(device) / 'profiles/os' / profile
    target = Path(framework) / 'profiles/os' / profile
    if not source.is_dir():
        if not target.is_dir():
            raise SystemExit(f'{profile}: neither the framework nor profiles/os provides this profile')
        return target
    if target.exists():
        if not (target / MARKER).is_file():
            raise SystemExit(f'{profile}: the framework now ships this profile; remove {source}')
        shutil.rmtree(target)
    shutil.copytree(source, target)
    (target / MARKER).write_text('Copied from the device repository by scripts/os_build.py.\n')
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('mode', choices=['show', 'install', 'require-images'])
    parser.add_argument('--framework', type=Path, default=ROOT / '.work/UniXNU')
    parser.add_argument('--allow-pending', action='store_true', help='install although image values are missing')
    args = parser.parse_args()
    if args.mode == 'show':
        lock = load_lock()
        print(json.dumps({key: lock[key] for key in ('os_profile', 'build', 'kernelcache_sha256')}, indent=2))
    elif args.mode == 'install':
        print(install_profile(args.framework.resolve(), allow_pending=args.allow_pending))
    else:
        require_images()


if __name__ == '__main__':
    main()
