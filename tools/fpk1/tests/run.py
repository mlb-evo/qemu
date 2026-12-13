"""Run local KSS/UI tests with deterministic Qt widget teardown.

Qt owns child widgets; delete them through its deferred-delete queue before
Python collects signal closures. This avoids shutdown crashes in the media
and board-computer tests when the whole suite shares one QApplication.
"""
import os
import sys
import unittest
from pathlib import Path

os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from PySide6.QtCore import QCoreApplication, QEvent
from PySide6.QtWidgets import QApplication


def main():
    app = QApplication.instance() or QApplication([])

    class Result(unittest.TextTestResult):
        def stopTest(self, test):
            for widget in app.topLevelWidgets():
                widget.close()
                widget.deleteLater()
            QCoreApplication.sendPostedEvents(None, QEvent.DeferredDelete)
            app.processEvents()
            super().stopTest(test)

    suite = unittest.defaultTestLoader.discover(str(Path(__file__).resolve().parent))
    result = unittest.TextTestRunner(verbosity=2, resultclass=Result).run(suite)
    return not result.wasSuccessful()


if __name__ == '__main__':
    raise SystemExit(main())
