from pathlib import Path
import shutil

Import("env")

project = Path(env.subst("$PROJECT_DIR"))
stage = Path(env.subst("$BUILD_DIR")) / "split-spiffs"
web = stage / "www"
web.mkdir(parents=True, exist_ok=True)

audio = env.subst("$PIOENV") in {
    "audio-player-s3", "audio-filter-replay-s3", "audio-filter-left-s3"
}
audio_pages = {"favicon.ico", "index.html", "logs.html", "radio.html", "speedtest.html"}
source = project / "data" / "www"
pages = [path for path in source.iterdir()
         if path.is_file() and (not audio or path.name in audio_pages)]
names = {path.name for path in pages}
for path in web.iterdir():
    if path.is_file() and path.name not in names:
        path.unlink()
for path in pages:
    shutil.copy2(path, web / path.name)

sound = stage / "startup.pcm"
if audio:
    shutil.copy2(project / "assets" / "startup.pcm", sound)
elif sound.exists():
    sound.unlink()

env.Replace(PROJECT_DATA_DIR=str(stage))
