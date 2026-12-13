"""Independent FPK1 status-lamp fixtures; merge with driving/assist inputs.

Each preset updates only its own field family. No synthetic CAN IDs or
unidentified ABS/airbag inputs are introduced.
"""
import sys
sys.dont_write_bytecode = True
from copy import deepcopy

LIGHTS = ('tt_flaActive_b','tt_highBeam_b','tt_lowBeam_b','tt_laserLight_b')
WARNINGS = ('tt_esp_b','tt_espOff_b','tt_brakeLining_b','tt_emergencyBrake_b')
GROUPS = {'light': 'Свет', 'warning': 'Предупреждения', 'belt': 'Ремни',
          'rdk': 'Лампа давления', 'trailer': 'Поворотник прицепа', 'test': 'Тест ламп',
          'coding': 'Индикация ближнего'}
PRESETS = {}
def add(key,title,messages):
    PRESETS[key]=(title,messages)

for key,title,active in (
    ('off','Выключен',()), ('low','Ближний',('tt_lowBeam_b',)),
    ('high','Ближний + дальний',('tt_lowBeam_b','tt_highBeam_b')),
    ('auto','Ближний + AUTO',('tt_lowBeam_b','tt_flaActive_b')),
    ('auto_high','AUTO + дальний',('tt_lowBeam_b','tt_flaActive_b','tt_highBeam_b')),
    ('laser','Дальний + лазер',('tt_lowBeam_b','tt_highBeam_b','tt_laserLight_b'))):
    add('light_'+key,title,{'TelltaleHMI_Display': {f:int(f in active) for f in LIGHTS}})
for value, title in enumerate(('Кодировка выключена', 'Кодировка включена')):
    add('coding_'+str(value), title, {'ConfigM_Application_Coding': {'extra_low_beam': value}})
for key,title,active in (
    ('off','Выключены',()),('esp','ESP',('tt_esp_b',)),
    ('esp_off','ESP OFF',('tt_espOff_b',)),('wear','Износ колодок',('tt_brakeLining_b',)),
    ('emergency','Экстренное торможение',('tt_emergencyBrake_b',)),
    ('all','Все предупреждения',WARNINGS)):
    add('warning_'+key,title,{'TelltaleHMI_Display':{f:int(f in active) for f in WARNINGS}})
for key,title,front,row2,row3 in (
    ('off','Выключены',0,(0,0,0),(0,0,0)),
    ('front','Передний ремень',1,(0,0,0),(0,0,0)),
    ('rear','Задний ряд: зелёный / красный / белый',0,(2,3,1),(0,0,0)),
    ('both','Оба задних ряда + передний',1,(2,3,1),(3,2,1)),
    ('buckled','Задние ремни: зелёные',0,(2,2,2),(2,2,2))):
    states=(*row2,*row3)
    status=front | sum((v&3) << (4+2*i) for i,v in enumerate(states))
    ext=sum((v>>2) << i for i,v in enumerate(states))
    add('belt_'+key,title,{'ZPM_HMI_Info':{'ZPM_acousticSync_uint16':status,
                                       'ZPM_akustik_sync_erweiter_uint8':ext}})
for value,title in enumerate(('Выключена','Включена','Мигает')):
    add('rdk_'+str(value),title,{'TelltaleHMI_Blink':{'rdk_hmi':value}})
for value,title in enumerate(('Выключен','Включён')):
    add('trailer_'+str(value),title,{'BlinkerStatus_TrailerOutput':{'active':value}})
TEST_FIELDS=('HighBeamIndicator','DimmedHeadLamp','HighBeamAssistant','HighBeamAssistantAUTO',
             'SeatBelt','ESPControl','ESPOFFControl','TPMS','TrailerFlasher')
for key,title,fields in (('off','Обычные сигналы',()),('all','Все запросы теста',TEST_FIELDS),
                       ('belt','Только ремень',('SeatBelt',)),
                       ('high','Только дальний',('HighBeamIndicator',)),
                       ('assist','Только значок ассистента',('HighBeamAssistant',)),
                       ('auto_label','Только надпись AUTO',('HighBeamAssistantAUTO',)),
                       ('low','Только ближний',('DimmedHeadLamp',))):
    add('test_'+key,title,{'ActTest_CommonSoftLEDs':{f:int(f in fields) for f in TEST_FIELDS},
                         'ActWarningLamp_Activate':{'active':int(key!='off')}})

def preset(key):
    return deepcopy(PRESETS[key][1])
