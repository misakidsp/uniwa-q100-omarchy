#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-side regression tests for q100-camera saving, burst naming, and CDAF logic."""

import sys
sys.dont_write_bytecode = True
import datetime
import importlib.machinery
import importlib.util
import os
import stat
import sys
import tempfile
import types

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

HAS_PYQT6 = True
try:
    from PyQt6.QtGui import QImage  # noqa: F401
except ImportError:
    HAS_PYQT6 = False

    class _Dummy:
        def __init__(self, *args, **kwargs):
            pass

        def __getattr__(self, _name):
            return _Dummy

    def _dummy_signal(*_args, **_kwargs):
        return _Dummy()

    class _FakeQImage:
        def __init__(self, w=32, h=24, _fmt=None):
            self.w, self.h = w, h

        def fill(self, _color):
            pass

        def save(self, path, _fmt="JPEG", _quality=94):
            try:
                with open(path, "wb") as f:
                    f.write(b"\xff\xd8\xff\xe0" + b"0" * 200 + b"\xff\xd9")
                return True
            except OSError:
                return False

    qt_root = types.ModuleType("PyQt6")
    qt_core = types.ModuleType("PyQt6.QtCore")
    qt_core.Qt = _Dummy
    qt_core.QTimer = _Dummy
    qt_core.pyqtSignal = _dummy_signal
    qt_core.QObject = object
    qt_core.QRect = _Dummy
    qt_gui = types.ModuleType("PyQt6.QtGui")
    qt_gui.QColor = _Dummy
    qt_gui.QFont = _Dummy
    qt_gui.QImage = _FakeQImage
    qt_gui.QKeyEvent = _Dummy
    qt_gui.QPainter = _Dummy
    qt_gui.QPen = _Dummy
    qt_gui.QPixmap = _Dummy
    qt_widgets = types.ModuleType("PyQt6.QtWidgets")
    for name in ("QApplication", "QHBoxLayout", "QLabel", "QMainWindow",
                 "QPushButton", "QVBoxLayout", "QWidget"):
        setattr(qt_widgets, name, _Dummy)
    sys.modules["PyQt6"] = qt_root
    sys.modules["PyQt6.QtCore"] = qt_core
    sys.modules["PyQt6.QtGui"] = qt_gui
    sys.modules["PyQt6.QtWidgets"] = qt_widgets
    QImage = _FakeQImage

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
APP_PATH = os.path.join(REPO, "apps", "q100-camera", "q100-camera")

loader = importlib.machinery.SourceFileLoader("q100_camera_app", APP_PATH)
spec = importlib.util.spec_from_loader("q100_camera_app", loader)
app_mod = importlib.util.module_from_spec(spec)
loader.exec_module(app_mod)


def test_burst_filenames_never_collide():
    with tempfile.TemporaryDirectory() as td:
        ts = datetime.datetime(2026, 12, 25, 21, 0, 0, 123000)
        paths = []
        for _ in range(5):
            p = app_mod.next_photo_path(td, "rear", now=ts)
            assert p not in paths, f"collision: {p}"
            with open(p, "wb") as f:
                f.write(b"x")
            paths.append(p)
        assert len(set(paths)) == 5
        assert paths[0].endswith("Q100_20261225_210000_123_rear.jpg")
        assert paths[1].endswith("Q100_20261225_210000_123_rear_01.jpg")


def test_atomic_save_success_and_failure():
    if HAS_PYQT6:
        from PyQt6.QtGui import QImage as RealQImage
        img = RealQImage(32, 24, RealQImage.Format.Format_RGB888)
        img.fill(0x336699)
    else:
        img = QImage(32, 24)

    with tempfile.TemporaryDirectory() as td:
        ok_path = os.path.join(td, "ok.jpg")
        ok, err = app_mod.save_qimage_atomic(img, ok_path, quality=94)
        assert ok, f"expected save success, got err={err}"
        assert os.path.exists(ok_path) and os.path.getsize(ok_path) > 100
        assert [f for f in os.listdir(td) if ".tmp." in f] == []

        if os.geteuid() != 0:
            ro_dir = os.path.join(td, "readonly")
            os.mkdir(ro_dir)
            os.chmod(ro_dir, stat.S_IRUSR | stat.S_IXUSR)
            try:
                fail_path = os.path.join(ro_dir, "fail.jpg")
                ok2, err2 = app_mod.save_qimage_atomic(img, fail_path, quality=94)
                assert not ok2, "expected save failure in read-only dir"
                assert err2 != ""
                assert not os.path.exists(fail_path)
            finally:
                os.chmod(ro_dir, stat.S_IRWXU)


def test_cdaf_fails_when_all_frames_fail():
    ok, best_pos, best_score = app_mod.run_cdaf_sweep(lambda _p: -1.0, initial_pos=280)
    assert not ok, "AF must report failure when no valid frames arrive"
    assert best_pos == 280
    assert best_score < 0.0


def test_cdaf_locks_on_peak():
    def synthetic_lens(pos):
        return max(0.0, 5000.0 - float((pos - 430) ** 2))

    ok, best_pos, best_score = app_mod.run_cdaf_sweep(synthetic_lens, initial_pos=280)
    assert ok
    assert abs(best_pos - 430) <= 30, f"unexpected peak {best_pos}"
    assert best_score > 4000.0


def main():
    test_burst_filenames_never_collide()
    test_atomic_save_success_and_failure()
    test_cdaf_fails_when_all_frames_fail()
    test_cdaf_locks_on_peak()
    mode = "PyQt6" if HAS_PYQT6 else "headless-stub"
    print(f"PASS: all q100-camera Python regression tests succeeded ({mode})!")


if __name__ == "__main__":
    main()
