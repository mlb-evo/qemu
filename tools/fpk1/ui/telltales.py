"""Local KSS status lamps, with independent light/warning/belt presets."""
import sys
sys.dont_write_bytecode = True
from PySide6.QtCore import QSignalBlocker
from PySide6.QtWidgets import QWidget,QVBoxLayout,QFormLayout,QComboBox,QLabel
from hmi.telltales import GROUPS,PRESETS

class TelltalesPanel(QWidget):
    def __init__(self,peer,report,parent=None):
        super().__init__(parent)
        self.peer,self.report=peer,report
        self.accepted={}
        self.controls={}
        root=QVBoxLayout(self)
        note=QLabel('Свет, предупреждения и ремни отправляются независимо от движения и ACC. '
                    'Свет фар также передаётся в FAS. Тест ламп не включает фары модели автомобиля.')
        note.setWordWrap(True)
        root.addWidget(note)
        form=QFormLayout()
        for group,title in GROUPS.items():
            combo=QComboBox()
            combo.addItem('Выберите…',None)
            for key,(label,_) in PRESETS.items():
                if key.startswith(group+'_'):combo.addItem(label,key)
            combo.setEnabled(peer is not None)
            self.controls[group]=combo
            self.accepted[group]=0
            combo.setProperty("telltale_group",group)
            combo.currentIndexChanged.connect(self.select)
            form.addRow(title,combo)
        root.addLayout(form)
        self.status=QLabel('Пресет не выбран.')
        self.status.setWordWrap(True)
        root.addWidget(self.status)
        root.addStretch(1)

    def select(self,index):
        control=self.sender()
        group=control.property("telltale_group")
        key=control.itemData(index)
        if key is None:return
        if not self.peer or not self.peer.set_assist('@telltales',None,key):
            with QSignalBlocker(control):control.setCurrentIndex(self.accepted[group])
            self.status.setText('Пресет не отправлен: KSS остановлен или очередь заполнена.')
            return
        self.accepted[group]=index
        text=GROUPS[group]+': '+PRESETS[key][0]
        self.status.setText(text)
        self.report(text)
