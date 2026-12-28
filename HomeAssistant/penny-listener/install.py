"""Sets up Hey Penny in this folder: its Python parts and the speech models."""

import hashlib
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import venv
from pathlib import Path

HERE = Path(__file__).resolve().parent
MODELS = HERE / "models"
PYTHON = HERE / ".venv" / "Scripts" / "python.exe"
PART = "epoch-13-avg-2-chunk-16-left-64"
RELEASES = "https://github.com/k2-fsa/sherpa-onnx/releases/download/"
# One fixed version, which cannot change
SPEECH = ("https://huggingface.co/csukuangfj/sherpa-onnx-nemo-parakeet-tdt-0.6b-v2-int8/resolve/"
          "c71fb9dd741f3f98f5149db796c59affd29341f3/")
# Each address, and the files wanted from it with their SHA-256. An archive holds several.
DOWNLOADS = (
    (RELEASES + "asr-models/silero_vad.onnx", {
        "silero_vad.onnx": "9e2449e1087496d8d4caba907f23e0bd3f78d91fa552479bb9c23ac09cbb1fd6"}),
    (RELEASES + "kws-models/sherpa-onnx-kws-zipformer-zh-en-3M-2025-12-20.tar.bz2", {
        f"wake/encoder-{PART}.int8.onnx": "408bbd740838c42d5bf6d1c5b80b3c88b616c7860b92d980328b5b068c76ae48",
        f"wake/decoder-{PART}.onnx": "63a22dd60f40fff082ac3e09afa507f6787da36df76ded2fbe145fa233e22c21",
        f"wake/joiner-{PART}.int8.onnx": "190d4067b4cc20b72a42a1916e69d92052000fb7051a427ebb1bc72a69207dc1",
        "wake/tokens.txt": "2d3f32311f9b692b964da3c90e830258d3e78e013cb0c992dbfb15cd5a1a71b0"}),
    *((SPEECH + name, {f"speech/{name}": sha}) for name, sha in {
        "tokens.txt": "ec182b70dd42113aff6c5372c75cac58c952443eb22322f57bbd7f53977d497d",
        "joiner.int8.onnx": "77a29f3e5ac7d37074e0af465391b80f314015d5b97f0f90c6c7767f1d56f428",
        "decoder.int8.onnx": "4d097bae3bac5c96018d5293ba39f1b657296102b142affda40378f38b020f41",
        "encoder.int8.onnx": "928beda4b0aeebed5f577a60d7047a798228073fc3d32782ed3e7526f5760353",
    }.items()),
)


def fetch(address, to):
    done = 0
    with urllib.request.urlopen(address, timeout=60) as answer, to.open("wb") as file:
        size = int(answer.headers.get("Content-Length") or 0)
        while part := answer.read(1 << 20):
            file.write(part)
            done += len(part)
            print(f"\r  {done / 1e6:.0f} of {size / 1e6:.0f} MB", end="", flush=True)
    print()


def right(path, expected):
    if not path.is_file():
        return False
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest() == expected


def models():
    MODELS.mkdir(exist_ok=True)
    for address, wanted in DOWNLOADS:
        if all(right(MODELS / name, sha) for name, sha in wanted.items()):
            continue
        name = address.rsplit("/", 1)[1]
        print(f"Fetching {name}")
        with tempfile.TemporaryDirectory(dir=MODELS) as made:
            got = Path(made) / name
            fetch(address, got)
            if name.endswith(".tar.bz2"):
                short = {n.rsplit("/", 1)[1] for n in wanted}
                with tarfile.open(got) as packed:
                    for file in packed:
                        inside = file.name.rsplit("/", 1)[-1]
                        if file.isfile() and inside in short and file.name.count("/") == 1:
                            with packed.extractfile(file) as source, (Path(made) / inside).open("wb") as out:
                                shutil.copyfileobj(source, out)
            for path, sha in wanted.items():
                new = Path(made) / path.rsplit("/", 1)[-1]
                if not right(new, sha):
                    raise SystemExit(f"{new.name} is damaged or has changed, so it was not kept. Try again later.")
                (MODELS / path).parent.mkdir(exist_ok=True)
                new.replace(MODELS / path)
    (MODELS / "wake" / "keywords.txt").write_text("HH EY1 P EH1 N IY0 @HEY_PENNY\n", encoding="utf-8", newline="\n")


def main():
    if sys.platform != "win32" or platform.machine() != "AMD64" or sys.maxsize < 2 ** 32:
        raise SystemExit("Hey Penny needs 64-bit Windows on an Intel or AMD processor, and 64-bit Python.")
    if not (3, 12) <= sys.version_info[:2] <= (3, 15):
        raise SystemExit(f"Hey Penny needs Python 3.12 to 3.15. This is {platform.python_version()}.")
    if not PYTHON.is_file():
        print("Making a Python of its own")
        venv.create(HERE / ".venv", with_pip=True)
    print("Fetching its Python parts")
    subprocess.run([PYTHON, "-m", "pip", "install", "-q", "--disable-pip-version-check", "--only-binary", ":all:",
                    "-r", HERE / "requirements.txt"], check=True)
    models()
    print("\nReady. Start it with Hey Penny.cmd")


if __name__ == "__main__":
    main()
