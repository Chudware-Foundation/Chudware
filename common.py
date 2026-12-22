# Shared paths. FFMPEG picks another ffmpeg; CHUDWARE_REPO is a checkout of master (fonts and logo).
import os
import shutil
from pathlib import Path

T = Path(__file__).resolve().parent
REPO = Path(os.environ.get('CHUDWARE_REPO', T.parent / 'Chudware'))
_app = Path(os.environ.get('APPDATA', '')) / 'Chudware/tools/ffmpeg/bin/ffmpeg.exe'
FF = os.environ.get('FFMPEG') or (str(_app) if _app.is_file() else shutil.which('ffmpeg')) or 'ffmpeg'
