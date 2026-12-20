#!/usr/bin/env python3
"""Build a signed USB app package for a previously installed full-screen library."""
from argparse import ArgumentParser
from hashlib import sha256
from pathlib import Path
from struct import pack
import json
import subprocess
import tempfile

APPS = (
    ('ID6FullBoostDeck', ()), ('ID6FullShiftDeck', ()), ('ID6FullMhdMaps', ()),
    ('ID6FullEngineCodes', ()), ('ID6FullRoadJet', ()), ('ID6FullBEAMer', ()),
    ('ID6FullLaunchDeck', ()), ('ID6FullWarmDeck', ()),
    ('ID6FullBootmod3Suite', ('bootmod3-qnx',)), ('ID6FullMgFlasher', ('mgflasher-qnx',)),
    ('ID6FullXDriveControl', ('xdrive-control-qnx',)),
    ('ID6FullHybridDeck', ('hybriddeck-collector-qnx',)),
    ('ID6FullSportDeck', ('sportdeck-collector-qnx',)),
    ('ID6FullDPFDeck', ('dpfdeck-collector-qnx',)),
    ('ID6FullDeckAppearance', ('deck-snow-qnx', 'deck-accent-qnx')),
)
FIRST_FULLSCREEN = 12


def signed_package(payload, profiles, names, sequence, key, trusted_key):
    if not 0 < sequence <= 0xffffffff:
        raise ValueError('Sequence must be a positive 32-bit number.')
    public = subprocess.check_output(['openssl','pkey','-in',str(key),'-pubout','-outform','DER'])
    if public != trusted_key.read_bytes():
        raise ValueError('Signing key does not match the installed updater key.')
    pairs = sorted({bytes.fromhex(profile['app']+profile['core']) for profile in profiles.values()
                    if not profile.get('capture_only')})
    if not pairs or len(pairs)>64 or any(len(pair)!=64 for pair in pairs):
        raise ValueError('Invalid firmware profile list.')
    body = bytearray(b'ID6UPD2\n'+pack('>II',sequence,len(pairs))+b''.join(pairs))
    body.extend(sha256((payload/'ID6LibraryLab/id6-library-fullscreen-qnx').read_bytes()).digest())
    for id_, (app, workers) in enumerate(APPS, FIRST_FULLSCREEN):
        if app not in names:
            continue
        for mask, layout in ((1,'800x480'),(2,'960x480'),(28,None)):
            body.extend(pack('>II',id_,mask))
            for file in (f'{app}.manifest',f'{app}.xml',f'lib{app}.so',*workers,f'{app}_ALL_Images.zip'):
                path = payload/app/file
                if layout and file in (f'{app}.xml',f'{app}_ALL_Images.zip'):
                    path = payload/'layouts'/layout/file
                data = path.read_bytes()
                if not data:
                    raise ValueError(f'Empty app file {file}.')
                body.extend(pack('>I',len(data)))
                body.extend(data)
    with tempfile.TemporaryDirectory() as directory:
        unsigned = Path(directory)/'unsigned'
        unsigned.write_bytes(body)
        signature = subprocess.check_output(['openssl','dgst','-sha256','-sign',str(key),str(unsigned)])
    if len(signature)!=384 or len(body)+len(signature)>32*1024*1024:
        raise ValueError('The USB updater requires RSA-3072 and a package no larger than 32 MiB.')
    return bytes(body)+signature


def main():
    parser=ArgumentParser(description=__doc__)
    parser.add_argument('--payload',type=Path,required=True)
    parser.add_argument('--profiles',type=Path,required=True)
    parser.add_argument('--sequence',type=int,required=True)
    parser.add_argument('--key',type=Path,required=True)
    parser.add_argument('--trusted-key',type=Path,default=Path(__file__).with_name('update-key.der'))
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('apps',nargs='+',choices=[name for name,_ in APPS])
    args=parser.parse_args()
    package=signed_package(args.payload,json.loads(args.profiles.read_text()),args.apps,args.sequence,args.key,args.trusted_key)
    args.output.write_bytes(package)


if __name__=='__main__':
    main()
