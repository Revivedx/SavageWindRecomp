# PyInstaller spec: the game code generator (tools/gen.py and its modules) as a standalone onedir helper, so the start
# screen's setup can build the game code on the player's machine without Python (runtime/gamebuild.c).
# `make gen-helper` -> build/helper/swgen/ (swgen[.exe] + _internal/). Same command line as gen.py.
import os
import sys

TOOLS = os.path.normpath(SPECPATH)

a = Analysis(
    [os.path.join(TOOLS, 'gen.py')],
    pathex=[TOOLS],
    binaries=[],
    datas=[],
    hiddenimports=[],
    excludes=['tkinter', 'pydoc', 'doctest', 'unittest', 'pdb', 'IPython', 'numpy', 'setuptools', '_distutils_hack',
              'pkg_resources', 'ssl', '_ssl', '_hashlib', '_multibytecodec', '_codecs_cn', '_codecs_hk',
              '_codecs_iso2022', '_codecs_jp', '_codecs_kr', '_codecs_tw', '_decimal',
              'capstone', 'unicorn'],
    noarchive=False,
)
pyz = PYZ(a.pure)
exe = EXE(
    pyz,
    a.scripts,
    [('hash_seed=0', None, 'OPTION')],  # (the same output every run)
    exclude_binaries=True,
    name='swgen',
    console=True,  # stderr = the progress lines the runtime reads (no window: CREATE_NO_WINDOW)
    strip=sys.platform == 'darwin',
    upx=False,
)
coll = COLLECT(exe, a.binaries, a.datas, strip=sys.platform == 'darwin', upx=False, name='swgen')
