#!/usr/bin/env python3
"""Create SkyAI's isolated training environment under <root>/training.

Runs only when the user clicks Training > Set up environment.
Keeps Python, the venv and all caches inside the SkyAI folder.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import urllib.request
import zipfile

PY_VERSION = "3.12.10"
PY_URL = f"https://www.python.org/ftp/python/{PY_VERSION}/python-{PY_VERSION}-embed-amd64.zip"
GET_PIP = "https://bootstrap.pypa.io/get-pip.py"


def emit(event, message="", **kw):
    obj = {"event": event, "message": message}
    obj.update(kw)
    print(json.dumps(obj), flush=True)


def version_of(exe):
    try:
        out = subprocess.check_output([exe, "-c", "import sys; print('%d.%d' % sys.version_info[:2])"],
                                      stderr=subprocess.DEVNULL, text=True, timeout=20).strip()
        return out
    except Exception:
        return ""


def supported(ver):
    return ver in ("3.11", "3.12", "3.13", "3.14")


def find_python(root):
    candidates = []
    local = os.path.join(root, "training", "python", "python.exe")
    if os.path.isfile(local):
        candidates.append(local)
    for name in ("python3.12", "python3.11", "python3.13", "python3.14", "python"):
        p = shutil.which(name)
        if p:
            candidates.append(p)
    for p in (r"C:\Program Files\Python312\python.exe", r"C:\Program Files\Python311\python.exe",
              r"C:\Program Files\Python313\python.exe", r"C:\Program Files\Python314\python.exe", r"C:\Python314\python.exe"):
        if os.path.isfile(p):
            candidates.append(p)
    for p in candidates:
        if supported(version_of(p)):
            return p
    return ""


def download(url, dest):
    if not url.startswith("https://"):
        raise RuntimeError("Only HTTPS downloads are allowed.")
    emit("progress", "Downloading " + url)
    req = urllib.request.Request(url, headers={"User-Agent": "SkyAI-TrainingSetup/0.8"})
    with urllib.request.urlopen(req, timeout=60) as r, open(dest, "wb") as f:
        shutil.copyfileobj(r, f)


def install_local_python(root):
    pydir = os.path.join(root, "training", "python")
    os.makedirs(pydir, exist_ok=True)
    zpath = os.path.join(root, "training", "cache", f"python-{PY_VERSION}-embed.zip")
    os.makedirs(os.path.dirname(zpath), exist_ok=True)
    download(PY_URL, zpath)
    with zipfile.ZipFile(zpath) as z:
        z.extractall(pydir)
    os.remove(zpath)
    # Enable site-packages in the embeddable distribution.
    for fn in os.listdir(pydir):
        if fn.endswith("._pth"):
            p = os.path.join(pydir, fn)
            lines = open(p, encoding="utf-8").read().splitlines()
            lines = [ln for ln in lines if ln.strip() != "#import site"]
            if "Lib\\site-packages" not in lines:
                lines.append("Lib\\site-packages")
            if "import site" not in lines:
                lines.append("import site")
            open(p, "w", encoding="utf-8").write("\n".join(lines) + "\n")
    py = os.path.join(pydir, "python.exe")
    gp = os.path.join(root, "training", "cache", "get-pip.py")
    download(GET_PIP, gp)
    subprocess.check_call([py, gp, "--no-warn-script-location"])
    os.remove(gp)
    return py


def run(cmd):
    emit("progress", " ".join(os.path.basename(c) if i == 0 else c for i, c in enumerate(cmd)))
    subprocess.check_call(cmd)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    args = ap.parse_args()
    root = os.path.abspath(args.root)
    drive = os.path.splitdrive(root)[0].upper()
    if drive == "D:":
        emit("error", "Training must not use D:.")
        return 2

    cache = os.path.join(root, "training", "cache")
    for sub in ("pip", "hf", "torch", "tmp"):
        os.makedirs(os.path.join(cache, sub), exist_ok=True)
    os.environ["PIP_CACHE_DIR"] = os.path.join(cache, "pip")
    os.environ["TMP"] = os.path.join(cache, "tmp")
    os.environ["TEMP"] = os.path.join(cache, "tmp")
    os.environ["HF_HOME"] = os.path.join(cache, "hf")

    py = find_python(root)
    if not py:
        emit("log", "No Python 3.11-3.14 found. Installing Python " + PY_VERSION + " inside the SkyAI folder.")
        py = install_local_python(root)
    emit("log", "Using " + py + " (Python " + version_of(py) + ")")

    venv = os.path.join(root, "training", ".venv")
    vpy = os.path.join(venv, "Scripts", "python.exe")
    if not os.path.isfile(vpy):
        emit("progress", "Creating training/.venv")
        try:
            run([py, "-m", "venv", venv])
        except subprocess.CalledProcessError:
            run([py, "-m", "pip", "install", "virtualenv"])
            run([py, "-m", "virtualenv", venv])
    if not os.path.isfile(vpy):
        emit("error", "Could not create training/.venv")
        return 2

    run([vpy, "-m", "pip", "install", "--upgrade", "pip"])
    run([vpy, "-m", "pip", "install", "torch", "--index-url", "https://download.pytorch.org/whl/cu126"])
    run([vpy, "-m", "pip", "install", "transformers", "peft", "accelerate", "bitsandbytes", "datasets",
         "safetensors", "sentencepiece", "protobuf", "gguf"])

    # llama.cpp LoRA converter ships with the fetched sources when present; gguf package is installed above.
    check = subprocess.run([vpy, "-c",
                            "import torch, transformers, peft, bitsandbytes; "
                            "print(torch.__version__, torch.cuda.is_available(), transformers.__version__)"],
                           capture_output=True, text=True)
    emit("log", (check.stdout or check.stderr).strip())
    if check.returncode != 0:
        emit("error", "Environment check failed.")
        return 2
    open(os.path.join(venv, ".skyai_ready"), "w").write("ok\n")
    emit("log", "Environment ready.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        emit("error", f"Setup command failed (exit {e.returncode}).")
        sys.exit(2)
    except Exception as e:
        emit("error", str(e))
        sys.exit(2)
