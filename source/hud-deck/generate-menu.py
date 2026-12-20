#!/usr/bin/env python3
"""Generate full-width HUD-Deck settings pages and the country picker."""
import json
from pathlib import Path
import xml.etree.ElementTree as ET

ROOT=Path(__file__).resolve().parent
country_data=json.loads((ROOT/'camera-counts.json').read_text())
countries=sorted(country_data.items(),key=lambda pair:pair[1]['name'])
tree=ET.Element('pluginApps')
app=ET.SubElement(tree,'pluginApp',applicationType='VehicleInformation',applicationWeight='209',text='HUD-Deck')
entry=ET.SubElement(app,'entryButton',id='1',action='10')
ET.SubElement(ET.SubElement(entry,'properties'),'property',id='23',value='2')
actions=ET.SubElement(app,'actions')
models=ET.SubElement(app,'models')
states=ET.SubElement(app,'hmiStates')
for mid in (50,54,57,58,59,60,61,62):
    ET.SubElement(models,'raDataModel',id=str(mid),modelType='Richtext')
for mid in (51,52,55,56,63):
    ET.SubElement(models,'raBoolModel',id=str(mid))
registered=set()
def register(action,target=None):
    if action in registered:return
    registered.add(action)
    if target is not None: ET.SubElement(actions,'hmiAction',id=str(action),target=str(target))
    else: ET.SubElement(actions,'raAction',id=str(action))
register(10,100)
component=1000
def page(state,text,parent=None):
    attrs={'id':str(state),'text':text}
    if parent is not None:attrs['parentId']=str(parent)
    return ET.SubElement(ET.SubElement(states,'hmiState',**attrs),'components')
def add(p,kind,text,row,col=0,action=None,target=None,model=None,wide=False):
    global component
    component+=1
    attrs={'id':str(component)}
    if text:attrs['text']=text
    if action is not None: attrs['action']=str(action);register(action,target)
    if model is not None:attrs['model']=str(model)
    element=ET.SubElement(p,kind,**attrs)
    pos=ET.SubElement(element,'properties')
    for k,v in [(20,62+565*col),(21,60+48*row),(9,1110 if wide else 545),(10,43)]:
        ET.SubElement(pos,'property',id=str(k),value=str(v))

p=page(100,'HUD-Deck')
add(p,'label','',0,model=50,wide=True)
add(p,'button','Show HUD',1,action=21)
add(p,'button','Always show HUD',1,1,action=22)
add(p,'button','HUD style',2,action=180,target=110)
add(p,'button','Rev bar settings',2,1,action=181,target=111)
add(p,'button','Red light camera / speed camera',3,action=183,target=185,wide=True)
add(p,'button','App information',4,action=28,target=103)
p=page(110,'HUD style',100)
add(p,'label','',0,model=61,wide=True)
choices=[(1,'Tach1')]
for i,(value,label) in enumerate(choices):
    add(p,'button',label,1+i//2,i%2,action=200+value)
p=page(111,'Rev bar settings',100)
add(p,'label','',0,model=54,wide=True)
add(p,'button','Shift point',1,action=24,target=101)
add(p,'button','Rev range',1,1,action=29,target=102)
add(p,'button','Shift indicator',2,action=340)
# Keep every page within the six visible rows. Selecting a page's last
# button advances to the next group; the iDrive Back button returns to its parent.
shift_points=[2000+250*i for i in range(19)]+[6200,6300,6400,6600]
shift_choices=sorted(enumerate(shift_points),key=lambda pair:pair[1])
shift_pages=[101,104,107,113,114]
for index,state in enumerate(shift_pages):
    p=page(state,'Shift point',111 if index==0 else shift_pages[index-1])
    add(p,'label','',0,model=54,wide=True)
    for action,value in shift_choices[index*5:(index+1)*5]:
        add(p,'button',f'{value:,} RPM',0,action=300+action)
    if index+1<len(shift_pages):
        add(p,'button','More shift points',0,action=501+index,target=shift_pages[index+1])
p=page(102,'Rev range',111)
add(p,'label','',0,model=62,wide=True)
for i in range(5):add(p,'button',f'{4000+i*1000:,} RPM',1+i//2,i%2,action=330+i)
p=page(185,'Red light camera / speed camera',100)
add(p,'button','Red light camera / speed camera warnings',0,action=25,wide=True)
add(p,'button','Orange camera warning',1,action=26)
add(p,'button','Warning distance',1,1,action=27,target=105)
add(p,'label','',2,model=60,wide=True)
add(p,'button','Select country',3,action=186,target=106,wide=True)
add(p,'label','',4,model=59,wide=True)
p=page(105,'Warning distance',185)
add(p,'label','',0,model=57,wide=True)
for i,n in enumerate([300,500,800]):add(p,'button',f'{n} metres',1+i//2,i%2,action=41+i)
groups=[countries[i:i+6] for i in range(0,len(countries),6)]
range_pages=[106,108,109,115,116]
for index,state in enumerate(range_pages):
    p=page(state,'Select country',185 if index==0 else range_pages[index-1])
    for group_index,g in enumerate(groups[index*5:(index+1)*5],index*5):
        start=g[0][1]['name'];end=g[-1][1]['name']
        add(p,'button',f'{start} - {end}',0,action=600+group_index,target=2000+group_index)
    if index+1<len(range_pages):
        add(p,'button','More countries',0,action=700+index,target=range_pages[index+1])
for index,g in enumerate(groups):
    p=page(2000+index,'Select country',range_pages[index//5])
    for code,data in g:
        value=ord(code[0])*256+ord(code[1])
        add(p,'button',data['name'],0,action=10000+value)
p=page(103,'HUD-Deck information',100)
add(p,'label','',0,model=58,wide=True)
add(p,'label','',1,model=59,wide=True)
add(p,'label','Camera coverage depends on the selected country.',2,wide=True)
add(p,'label','Your factory HUD is detected automatically.',3,wide=True)
add(p,'button','Back',0,action=182,target=100)
# All actionable controls use the regular RHMI button. This matches the
# rotary focus behavior of the other full-screen apps. Labels never take focus.
select_action=9000
for state in states:
    controls=state.findall('components/button')
    labels=state.findall('components/label')
    if len(controls)>6:
        raise ValueError(f"Too many visible controls on HUD page {state.get('id')}")
    for index,control in enumerate(controls):
        control.set('selectAction',str(select_action))
        register(select_action)
        select_action+=1
        for prop,value in zip(control.find('properties'),(48,94+50*index,1184,44)):
            prop.set('value',str(value))
    for index,label in enumerate(labels):
        props=label.find('properties')
        for prop,value in zip(props,(48,394+index*20,1184,18)):
            prop.set('value',str(value))
        ET.SubElement(props,'property',id='2',value='false')
        ET.SubElement(props,'property',id='3',value='true')
ET.indent(tree,'  ')
out=ROOT/'extended/plugin/HUDDeck.xml'
ET.ElementTree(tree).write(out,encoding='utf-8',xml_declaration=True)
manifest=ROOT/'extended/plugin/ExtendedHUD.manifest'
(ROOT/'extended/plugin/HUDDeck.manifest').write_text(manifest.read_text().replace('ExtendedHUD','HUDDeck').replace('<id>121</id>','<id>249</id>'))
