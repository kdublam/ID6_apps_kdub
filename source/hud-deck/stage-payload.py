#!/usr/bin/env python3
"""Stage the compiled HUD-Deck package into the desktop installer's payload."""
import argparse
import shutil
import runpy
from fractions import Fraction
import sys
from pathlib import Path

ROOT=Path(__file__).resolve().parent
sys.path.insert(0,str(ROOT.parent/'tools'))
from menu_preview import preview_directory

parser=argparse.ArgumentParser()
parser.add_argument("payload",type=Path)
args=parser.parse_args()
target=args.payload/'HUDDeck'
target.mkdir(parents=True,exist_ok=True)
for name in ('HUDDeck.xml','HUDDeck.manifest','cds.txt','hud-auto.sh'):
    shutil.copyfile(ROOT/'extended/plugin'/name,target/name)
for name in ('libHUDDeck.so','hud-sportbar-qnx','shift-deck-qnx'):
    shutil.copy2(ROOT/'extended/out'/name,target/name)
for name in ('hud-f15.so','hud-f30.so','hud-sport.so'):
    shutil.copy2(ROOT/'out'/name,target/name)
for p in sorted((ROOT/'extended/plugin/cameras').glob('camera-*.txt')):
    shutil.copyfile(p,target/p.name)
preview_directory(target)
layout_tools=runpy.run_path(str(ROOT.parent/'tools/desktop-installer/stage-payload.py'))
source=(target/'HUDDeck.xml').read_bytes()
images=(target/'HUDDeck_ALL_Images.zip').read_bytes()
for width,height in ((800,480),(960,480)):
    compact_width=layout_tools['content_width'](width,height)
    factor=Fraction(compact_width,1260)
    folder=args.payload/'layouts'/f'{width}x{height}'
    folder.mkdir(parents=True,exist_ok=True)
    scaled=layout_tools['compact_xml'](source,factor,horizontal_only=True)
    layout_tools['check_bounds'](scaled,compact_width,'HUDDeck')
    (folder/'HUDDeck.xml').write_bytes(scaled)
    (folder/'HUDDeck_ALL_Images.zip').write_bytes(layout_tools['compact_images'](images,factor,preview_only=True))
print(f"Staged {len(list(target.iterdir()))} HUD-Deck files")
