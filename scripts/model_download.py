#!/usr/bin/env python3
"""SkyAI Isolated Model Download Helper (stdlib-only, zero pip dependencies).

Spawned by SkyAI.exe (without a shell) ONLY when the user clicks
Studio > Models > "Download URL" > Download. SkyAI.exe itself links ZERO
networking DLLs. Bots have no tool that can launch this helper.

Security guarantees (shared with scripts/web_helper.py):
  - HTTPS only (plain http:// is rejected, including on redirects).
  - Rejects localhost / *.local / *.internal and any raw or DNS-resolved IP
    that is private, loopback, link-local, multicast, reserved, or unspecified.
  - Re-validates every redirect target (scheme + SSRF + security_policy.json).
  - Honours <workspace>/security_policy.json allowed_domains / blocked_domains.

Protocol: prints one JSON object per line on stdout:
  {"event":"meta","total":N,"filename":"...","expected_sha256":"..."}
  {"event":"progress","done":N,"total":M}
  {"event":"done","bytes":N,"sha256":"...","expected_sha256":"...","filename":"..."}
  {"event":"error","error":"...","code":"..."}
The file is written ONLY to the --out partial path given by SkyAI; SkyAI
inspects it and moves it into place.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import urllib.error
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import web_helper  # noqa: E402  (shared SSRF / policy validation)

USER_AGENT = "SkyAI-ModelDownloader/0.7 (Local-First Private Assistant)"
CHUNK = 1024 * 1024
DISK_MARGIN = 256 * 1024 * 1024  # keep 256 MiB free after the download
TIMEOUT_SEC = 30
MAX_REDIRECTS = 8

_SHA256_RE = re.compile(r"^[0-9a-fA-F]{64}$")


def emit(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


class DownloadError(Exception):
    def __init__(self, message, code="error"):
        super().__init__(message)
        self.code = code


def validate_download_url(url, policy, resolve_dns=True):
    """HTTPS-only + shared SSRF/LAN + security_policy.json checks."""
    if not url or not isinstance(url, str) or not url.strip():
        return False, "Empty URL."
    url = url.strip()
    try:
        parsed = urllib.parse.urlparse(url)
    except Exception as e:
        return False, f"Malformed URL: {e}"
    scheme = (parsed.scheme or "").lower()
    if scheme != "https":
        return False, f"Blocked scheme '{scheme or '(none)'}': model downloads must use https://."
    if parsed.username or parsed.password:
        return False, "URLs with embedded credentials are not allowed."
    return web_helper.validate_url(url, policy=policy, resolve_dns=resolve_dns)


_HF_HOSTS = {"huggingface.co", "www.huggingface.co", "hf.co", "www.hf.co"}


def normalize_model_url(url):
    """Turn Hugging Face page (/blob/) links into direct /resolve/ download links."""
    url = (url or "").strip().strip('"').strip("'").strip()
    if url.startswith("hf://"):
        url = "https://huggingface.co/" + url[len("hf://"):]
    try:
        p = urllib.parse.urlparse(url)
    except Exception:
        return url
    host = (p.hostname or "").lower()
    if host in _HF_HOSTS:
        path = p.path
        path = re.sub(r"^/([^/]+/[^/]+)/(blob|resolve)/", r"/\1/resolve/", path, count=1)
        # hf.co / www.* -> huggingface.co
        netloc = "huggingface.co"
        return urllib.parse.urlunparse(("https" if p.scheme.lower() in ("https", "") else p.scheme,
                                        netloc, path, "", p.query, ""))
    return url


def filename_from_url(url):
    try:
        p = urllib.parse.urlparse(url)
    except Exception:
        return ""
    path = urllib.parse.unquote(p.path or "")
    name = path.rstrip("/").rsplit("/", 1)[-1]
    return name


def sanitize_filename(name):
    """Return a safe bare *.gguf filename, or '' if impossible."""
    if not name:
        return ""
    name = urllib.parse.unquote(str(name)).replace("\\", "/")
    name = name.rsplit("/", 1)[-1]
    if re.match(r"^[A-Za-z]:", name):
        name = name[2:]
    m_ads = re.search(r"\.gguf:", name, re.I)
    if m_ads:
        # NTFS alternate data stream suffix
        name = name[: m_ads.start() + 5]
    out = []
    for ch in name:
        if ord(ch) < 32 or ch in '<>:"/\\|?*':
            out.append("_")
        else:
            out.append(ch)
    name = "".join(out).strip().strip(".").strip()
    name = re.sub(r"_+", "_", name)
    if not name:
        return ""
    stem, ext = os.path.splitext(name)
    if ext.lower() != ".gguf":
        return ""
    stem = stem.strip().strip(".").strip()
    if not stem:
        return ""
    reserved = {"CON", "PRN", "AUX", "NUL"} | {f"COM{i}" for i in range(1, 10)} | {f"LPT{i}" for i in range(1, 10)}
    if stem.upper() in reserved:
        stem = "_" + stem
    if len(stem) > 150:
        stem = stem[:150]
    return stem + ".gguf"  # extension normalised


def filename_from_disposition(value):
    if not value:
        return ""
    m = re.search(r"filename\*\s*=\s*([^;]+)", value, re.I)
    if m:
        v = m.group(1).strip().strip('"')
        if "''" in v:
            v = v.split("''", 1)[1]
        return urllib.parse.unquote(v)
    m = re.search(r'filename\s*=\s*"([^"]+)"', value, re.I)
    if m:
        return m.group(1)
    m = re.search(r"filename\s*=\s*([^;]+)", value, re.I)
    if m:
        return m.group(1).strip()
    return ""


def _clean_sha(v):
    if not v:
        return ""
    v = v.strip()
    if v.lower().startswith("sha256:"):
        v = v[7:]
    v = v.strip('"')
    if v.lower().startswith("sha256:"):
        v = v[7:]
    return v.lower() if _SHA256_RE.match(v) else ""


class RecordingRedirectHandler(urllib.request.HTTPRedirectHandler):
    """Re-validates each redirect (HTTPS + SSRF + policy) and records hash headers."""
    max_redirections = MAX_REDIRECTS

    def __init__(self, policy, seen_headers):
        super().__init__()
        self._policy = policy
        self._seen = seen_headers

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        newurl = urllib.parse.urljoin(req.full_url, newurl)
        ok, reason = validate_download_url(newurl, self._policy, resolve_dns=True)
        if not ok:
            raise DownloadError(f"Redirect blocked: {reason}", "blocked")
        if headers is not None:
            self._seen.append(headers)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def expected_sha_from_headers(header_sets):
    # Prefer headers that Hugging Face sets for LFS objects.
    for key in ("X-Linked-ETag", "X-Linked-Etag", "X-Checksum-SHA256", "X-SHA256"):
        for h in header_sets:
            v = _clean_sha(h.get(key))
            if v:
                return v
    for h in header_sets:
        v = _clean_sha(h.get("ETag"))
        if v:
            return v
    return ""


def _http_error_message(e):
    code = e.code
    if code in (401,):
        return ("Access denied (HTTP 401). This model is gated or private: accept its licence on the host "
                "and download it manually, then copy it into models\\."), "gated"
    if code in (403,):
        return ("Access denied (HTTP 403). The model may be gated/private, or the link has expired. "
                "Download it manually from the host if you have access."), "gated"
    if code == 404:
        return "File not found (HTTP 404). Check the URL points at a .gguf file.", "not_found"
    if code == 429:
        return "Rate limited by the host (HTTP 429). Try again later.", "rate_limited"
    return f"HTTP error {code}: {e.reason}", "http"


def cmd_download(url, out_path, workspace, max_bytes=0):
    policy = web_helper.load_security_policy(workspace)
    url = normalize_model_url(url)
    ok, reason = validate_download_url(url, policy, resolve_dns=True)
    if not ok:
        raise DownloadError(reason, "blocked")

    seen = []
    opener = urllib.request.build_opener(RecordingRedirectHandler(policy, seen))
    headers = {"User-Agent": USER_AGENT, "Accept": "*/*", "Accept-Encoding": "identity"}
    if max_bytes and max_bytes > 0:
        headers["Range"] = f"bytes=0-{int(max_bytes) - 1}"
    req = urllib.request.Request(url, headers=headers, method="GET")
    try:
        resp = opener.open(req, timeout=TIMEOUT_SEC)
    except urllib.error.HTTPError as e:
        msg, code = _http_error_message(e)
        raise DownloadError(msg, code)
    except DownloadError:
        raise
    except urllib.error.URLError as e:
        raise DownloadError(f"Connection failed: {e.reason}", "network")
    except Exception as e:
        raise DownloadError(f"Connection failed: {e}", "network")

    with resp:
        final_url = resp.geturl()
        ok, reason = validate_download_url(final_url, policy, resolve_dns=True)
        if not ok:
            raise DownloadError(f"Final URL blocked: {reason}", "blocked")
        seen.append(resp.headers)

        status = getattr(resp, "status", 200)
        total = 0
        cr = resp.headers.get("Content-Range")
        if status == 206 and cr and "/" in cr:
            try:
                total = int(cr.rsplit("/", 1)[1])
            except ValueError:
                total = 0
        else:
            try:
                total = int(resp.headers.get("Content-Length") or 0)
            except ValueError:
                total = 0
        if max_bytes and max_bytes > 0:
            total = min(total, max_bytes) if total else max_bytes

        ctype = (resp.headers.get("Content-Type") or "").lower()
        if "text/html" in ctype:
            raise DownloadError("The URL returned a web page, not a .gguf file. Use a direct file link "
                                "or a Hugging Face /blob/ or /resolve/ link.", "not_gguf")

        name = sanitize_filename(filename_from_disposition(resp.headers.get("Content-Disposition")))
        if not name:
            name = sanitize_filename(filename_from_url(final_url))
        if not name:
            name = sanitize_filename(filename_from_url(url))

        expected = expected_sha_from_headers(seen)

        out_dir = os.path.dirname(os.path.abspath(out_path))
        os.makedirs(out_dir, exist_ok=True)
        free = shutil.disk_usage(out_dir).free
        if total and free < total + DISK_MARGIN:
            raise DownloadError(
                f"Not enough free disk space: need {total / 2**20:.0f} MiB (+256 MiB margin), "
                f"{free / 2**20:.0f} MiB free.", "disk")

        emit({"event": "meta", "total": total, "filename": name, "expected_sha256": expected})

        hasher = hashlib.sha256()
        done = 0
        limit = max_bytes if (max_bytes and max_bytes > 0) else 0
        last_emit = 0
        try:
            with open(out_path, "wb") as f:
                while True:
                    want = CHUNK
                    if limit:
                        if done >= limit:
                            break
                        want = min(CHUNK, limit - done)
                    chunk = resp.read(want)
                    if not chunk:
                        break
                    if done == 0 and not chunk.startswith(b"GGUF") and not limit:
                        raise DownloadError("Downloaded content is not a GGUF file (bad magic).", "not_gguf")
                    f.write(chunk)
                    hasher.update(chunk)
                    done += len(chunk)
                    if done - last_emit >= 4 * CHUNK or done == total:
                        emit({"event": "progress", "done": done, "total": total})
                        last_emit = done
                    if done % (64 * CHUNK) < CHUNK:
                        if shutil.disk_usage(out_dir).free < DISK_MARGIN // 2:
                            raise DownloadError("Disk almost full; download aborted.", "disk")
        except BaseException:
            try:
                if os.path.exists(out_path):
                    os.remove(out_path)
            except OSError:
                pass
            raise

        if not limit and total and done != total:
            try:
                os.remove(out_path)
            except OSError:
                pass
            raise DownloadError(f"Download incomplete: got {done} of {total} bytes.", "incomplete")

        emit({"event": "done", "bytes": done, "sha256": hasher.hexdigest(),
              "expected_sha256": expected, "filename": name})
    return 0


def cmd_normalize(url):
    n = normalize_model_url(url)
    name = sanitize_filename(filename_from_url(n))
    emit({"event": "normalize", "url": n, "filename": name})
    return 0


def cmd_self_test():
    failures = []
    cases = {
        "https://huggingface.co/Qwen/Qwen3-0.6B-GGUF/blob/main/Qwen3-0.6B-Q8_0.gguf":
            "https://huggingface.co/Qwen/Qwen3-0.6B-GGUF/resolve/main/Qwen3-0.6B-Q8_0.gguf",
        "https://huggingface.co/Qwen/Qwen3-0.6B-GGUF/resolve/main/Qwen3-0.6B-Q8_0.gguf?download=true":
            "https://huggingface.co/Qwen/Qwen3-0.6B-GGUF/resolve/main/Qwen3-0.6B-Q8_0.gguf?download=true",
        "https://hf.co/org/repo/blob/main/sub/Model.gguf":
            "https://huggingface.co/org/repo/resolve/main/sub/Model.gguf",
    }
    for src, want in cases.items():
        got = normalize_model_url(src)
        if got != want:
            failures.append(f"normalize {src} -> {got}, want {want}")

    for bad in ["http://huggingface.co/a/b/resolve/main/x.gguf", "file:///C:/x.gguf",
                "https://127.0.0.1/x.gguf", "https://192.168.0.10/x.gguf", "https://localhost/x.gguf",
                "https://[::1]/x.gguf", "https://user:pw@example.com/x.gguf", "ftp://example.com/x.gguf"]:
        ok, _ = validate_download_url(bad, None, resolve_dns=False)
        if ok:
            failures.append(f"FAILED TO BLOCK {bad}")
    ok, _ = validate_download_url("https://huggingface.co/a/b/resolve/main/x.gguf", None, resolve_dns=False)
    if not ok:
        failures.append("valid https URL rejected")
    ok, _ = validate_download_url("https://huggingface.co/x.gguf",
                                  {"allowed_domains": [], "blocked_domains": ["huggingface.co"]}, resolve_dns=False)
    if ok:
        failures.append("policy blocked_domains not honoured")

    fn_cases = {
        "Qwen3-0.6B-Q8_0.gguf": "Qwen3-0.6B-Q8_0.gguf",
        "..\\..\\evil.gguf": "evil.gguf",
        "../../evil.gguf": "evil.gguf",
        "C:\\Windows\\x.gguf": "x.gguf",
        "a<b>:c|.gguf": "a_b_c_.gguf",
        "CON.gguf": "_CON.gguf",
        "model.gguf:stream": "model.gguf",
        "  spaced.GGUF  ": "spaced.gguf",
        "readme.md": "",
        "": "",
        "My%20Model.gguf": "My Model.gguf",
    }
    for src, want in fn_cases.items():
        got = sanitize_filename(src)
        if got != want:
            failures.append(f"sanitize {src!r} -> {got!r}, want {want!r}")

    for good in ["model.safetensors", "config.json", "tokenizer.json"]:
        if not weight_file_allowed(good):
            failures.append("weights allow " + good)
    for bad in ["pytorch_model.bin", "model.pt", "modeling_qwen.py", "x.pkl", "../config.json", "sub/model.safetensors"]:
        if weight_file_allowed(bad):
            failures.append("weights failed to block " + bad)
    if parse_hf_repo("https://huggingface.co/Qwen/Qwen3-0.6B") != "Qwen/Qwen3-0.6B":
        failures.append("repo parse url")
    if parse_hf_repo("Qwen/Qwen3-0.6B") != "Qwen/Qwen3-0.6B":
        failures.append("repo parse id")

    if failures:
        print(json.dumps({"ok": False, "failures": failures}, indent=2))
        return 1
    print(json.dumps({"ok": True, "network_calls_made": 0}))
    return 0



# ---------------------------------------------------------------------------
# Training weights: original Hugging Face files (safetensors + config/tokenizer).
# Never downloads pickle weights (.bin/.pt/.pth) or Python code.
# ---------------------------------------------------------------------------

WEIGHT_ALLOWED = {
    "config.json", "generation_config.json", "tokenizer.json", "tokenizer_config.json",
    "special_tokens_map.json", "vocab.json", "merges.txt", "added_tokens.json",
    "chat_template.jinja", "tokenizer.model",
}
WEIGHT_BLOCKED_EXT = (".bin", ".pt", ".pth", ".pkl", ".pickle", ".ckpt", ".py", ".h5", ".msgpack", ".onnx")


def weight_file_allowed(name):
    base = name.replace("\\", "/").split("/")[-1]
    low = base.lower()
    if "/" in name.replace("\\", "/").strip("/"):
        return False
    if low.endswith(WEIGHT_BLOCKED_EXT):
        return False
    if low.endswith(".safetensors"):
        return bool(re.match(r"^[A-Za-z0-9._-]+\.safetensors$", base))
    return base in WEIGHT_ALLOWED


def parse_hf_repo(text):
    text = (text or "").strip()
    m = re.match(r"^https://(?:www\.)?(?:huggingface\.co|hf\.co)/([^/\s]+)/([^/\s?#]+)", text)
    if m:
        return m.group(1) + "/" + m.group(2)
    if re.match(r"^[A-Za-z0-9][A-Za-z0-9._-]*/[A-Za-z0-9][A-Za-z0-9._-]*$", text):
        return text
    return ""


def _open_checked(url, policy):
    ok, reason = validate_download_url(url, policy, resolve_dns=True)
    if not ok:
        raise DownloadError(reason, "blocked")
    seen = []
    opener = urllib.request.build_opener(RecordingRedirectHandler(policy, seen))
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT, "Accept": "*/*", "Accept-Encoding": "identity"})
    try:
        resp = opener.open(req, timeout=TIMEOUT_SEC)
    except urllib.error.HTTPError as e:
        msg, code = _http_error_message(e)
        raise DownloadError(msg, code)
    except DownloadError:
        raise
    except Exception as e:
        raise DownloadError(f"Connection failed: {e}", "network")
    ok, reason = validate_download_url(resp.geturl(), policy, resolve_dns=True)
    if not ok:
        resp.close()
        raise DownloadError(f"Final URL blocked: {reason}", "blocked")
    return resp


def cmd_weights(repo_text, root):
    repo = parse_hf_repo(repo_text)
    if not repo:
        raise DownloadError("Enter a Hugging Face repo like Qwen/Qwen3-0.6B or its https URL.", "bad_repo")
    policy = web_helper.load_security_policy(root)
    api = "https://huggingface.co/api/models/" + repo
    with _open_checked(api, policy) as resp:
        info = json.loads(resp.read().decode("utf-8"))
    names = [s.get("rfilename", "") for s in info.get("siblings", []) if isinstance(s, dict)]
    wanted = [n for n in names if weight_file_allowed(n)]
    if not any(n.lower().endswith(".safetensors") for n in wanted):
        raise DownloadError("This repo has no safetensors weights. Pickle weights are not downloaded.", "no_safetensors")
    if "config.json" not in wanted:
        raise DownloadError("This repo has no config.json.", "no_config")

    dest = os.path.join(root, "training", "weights", repo.split("/")[-1])
    os.makedirs(dest, exist_ok=True)
    emit({"event": "log", "message": f"Downloading {len(wanted)} files to {dest}"})
    for name in wanted:
        url = "https://huggingface.co/" + repo + "/resolve/main/" + urllib.parse.quote(name)
        target = os.path.join(dest, name)
        part = target + ".skyai.part"
        with _open_checked(url, policy) as resp:
            total = int(resp.headers.get("Content-Length") or 0)
            free = shutil.disk_usage(dest).free
            if total and free < total + DISK_MARGIN:
                raise DownloadError("Not enough free disk space for " + name, "disk")
            done = 0
            first = True
            try:
                with open(part, "wb") as f:
                    while True:
                        chunk = resp.read(CHUNK)
                        if not chunk:
                            break
                        if first and name.lower().endswith(".safetensors"):
                            if len(chunk) < 9 or chunk[:1] in (b"{", b"<"):
                                raise DownloadError(name + " is not a safetensors file.", "bad_file")
                        first = False
                        f.write(chunk)
                        done += len(chunk)
            except BaseException:
                if os.path.exists(part):
                    os.remove(part)
                raise
        if total and done != total:
            os.remove(part)
            raise DownloadError(f"Incomplete download: {name}", "incomplete")
        os.replace(part, target)
        emit({"event": "progress", "message": f"Saved {name} ({done / 2**20:.1f} MiB)"})
    emit({"event": "log", "message": "Weights ready: " + dest})
    emit({"event": "done", "path": dest})
    return 0

def main():
    ap = argparse.ArgumentParser(description="SkyAI isolated stdlib-only model download helper")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("download")
    p.add_argument("url")
    p.add_argument("--out", required=True, help="Partial file path to write")
    p.add_argument("--workspace", default="")
    p.add_argument("--max-bytes", type=int, default=0, help="Test only: stop after N bytes (Range request)")

    n = sub.add_parser("normalize")
    n.add_argument("url")

    w = sub.add_parser("weights")
    w.add_argument("repo")
    w.add_argument("--root", required=True)

    sub.add_parser("self-test")

    args = ap.parse_args()
    try:
        if args.cmd == "self-test":
            sys.exit(cmd_self_test())
        if args.cmd == "weights":
            sys.exit(cmd_weights(args.repo, args.root))
        if args.cmd == "normalize":
            sys.exit(cmd_normalize(args.url))
        sys.exit(cmd_download(args.url, args.out, args.workspace, args.max_bytes))
    except DownloadError as e:
        try:
            if args.cmd == "download" and os.path.exists(args.out):
                os.remove(args.out)
        except OSError:
            pass
        emit({"event": "error", "error": str(e), "code": e.code})
        sys.exit(2)
    except KeyboardInterrupt:
        sys.exit(130)
    except Exception as e:
        emit({"event": "error", "error": f"Helper error: {e}", "code": "error"})
        sys.exit(3)


if __name__ == "__main__":
    main()
