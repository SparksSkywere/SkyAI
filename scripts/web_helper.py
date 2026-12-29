#!/usr/bin/env python3
"""SkyAI Isolated Web Helper (stdlib-only, zero pip dependencies).

SkyAI.exe itself links ZERO networking DLLs. When the user explicitly arms web
access in the top bar AND enables Allow Web on a bot AND approves the in-chat
tool card, SkyAI spawns this tiny isolated helper for web_search / web_fetch.

Security guarantees:
  - Only http:// and https:// schemes are permitted.
  - Rejects localhost, *.localhost, *.local, *.internal, and any raw or DNS-
    resolved IP that is private, loopback, link-local, multicast, reserved, or
    unspecified (SSRF / LAN protection).
  - Re-validates every HTTP redirect target against the same SSRF rules.
  - Supports optional <workspace>/security_policy.json with allowed_domains and
    blocked_domains lists.
"""

import argparse
import html
import ipaddress
import json
import os
import re
import socket
import sys
import urllib.error
import urllib.parse
import urllib.request
from html.parser import HTMLParser


USER_AGENT = "SkyAI-WebHelper/0.6 (Local-First Private Assistant)"
MAX_DOWNLOAD_BYTES = 256 * 1024  # 256 KiB cap
DEFAULT_TIMEOUT_SEC = 12


def load_security_policy(workspace_root):
    policy = {"allowed_domains": [], "blocked_domains": []}
    if not workspace_root:
        return policy
    path = os.path.join(workspace_root, "security_policy.json")
    if not os.path.isfile(path):
        return policy
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
        if isinstance(data.get("allowed_domains"), list):
            policy["allowed_domains"] = [
                str(d).strip().lower().lstrip(".") for d in data["allowed_domains"] if str(d).strip()
            ]
        if isinstance(data.get("blocked_domains"), list):
            policy["blocked_domains"] = [
                str(d).strip().lower().lstrip(".") for d in data["blocked_domains"] if str(d).strip()
            ]
    except Exception:
        pass
    return policy


def _domain_matches(host, pattern):
    host = host.lower().rstrip(".")
    pattern = pattern.lower().lstrip(".").rstrip(".")
    return host == pattern or host.endswith("." + pattern)


def _is_blocked_ip(ip_obj):
    return (
        ip_obj.is_private
        or ip_obj.is_loopback
        or ip_obj.is_link_local
        or ip_obj.is_multicast
        or ip_obj.is_reserved
        or ip_obj.is_unspecified
    )


def validate_url(url, policy=None, resolve_dns=True):
    """Validate URL against scheme, SSRF/LAN IP, and domain policy.
    Returns (ok: bool, reason: str).
    """
    if not url or not isinstance(url, str):
        return False, "Empty URL."

    url = url.strip()
    try:
        parsed = urllib.parse.urlparse(url)
    except Exception as e:
        return False, f"Malformed URL: {e}"

    scheme = (parsed.scheme or "").lower()
    if scheme not in ("http", "https"):
        return False, f"Blocked scheme '{scheme or '(none)'}': only http:// and https:// are allowed."

    host = (parsed.hostname or "").strip().lower().rstrip(".")
    if not host:
        return False, "URL is missing a hostname."

    if (
        host == "localhost"
        or host.endswith(".localhost")
        or host.endswith(".local")
        or host.endswith(".internal")
        or host.endswith(".lan")
    ):
        return False, f"Blocked local hostname '{host}'."

    # Check raw IP literal first (offline, no DNS)
    try:
        raw_ip = ipaddress.ip_address(host)
        if _is_blocked_ip(raw_ip):
            return False, f"Blocked private/loopback/reserved IP '{host}'."
    except ValueError:
        raw_ip = None

    # Optional workspace domain policy
    if policy:
        for blk in policy.get("blocked_domains") or []:
            if _domain_matches(host, blk):
                return False, f"Domain '{host}' is blocked by security_policy.json."
        allowed = policy.get("allowed_domains") or []
        if allowed and not any(_domain_matches(host, a) for a in allowed):
            return False, f"Domain '{host}' is not in security_policy.json allowed_domains."

    # DNS resolution check (prevents DNS rebinding / LAN aliases)
    if resolve_dns and raw_ip is None:
        try:
            infos = socket.getaddrinfo(host, parsed.port or (443 if scheme == "https" else 80), type=socket.SOCK_STREAM)
        except socket.gaierror as e:
            return False, f"DNS lookup failed for '{host}': {e}"
        except Exception as e:
            return False, f"Address resolution error for '{host}': {e}"

        if not infos:
            return False, f"No IP addresses resolved for '{host}'."

        for info in infos:
            addr_str = info[4][0]
            try:
                resolved_ip = ipaddress.ip_address(addr_str)
            except ValueError:
                return False, f"Invalid resolved IP '{addr_str}'."
            if _is_blocked_ip(resolved_ip):
                return False, f"Blocked SSRF: '{host}' resolved to non-public IP '{addr_str}'."

    return True, "ok"


class SafeRedirectHandler(urllib.request.HTTPRedirectHandler):
    def __init__(self, policy):
        super().__init__()
        self._policy = policy

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        ok, reason = validate_url(newurl, policy=self._policy, resolve_dns=True)
        if not ok:
            raise urllib.error.URLError(f"Redirect blocked: {reason}")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def safe_http_get(url, policy, timeout=DEFAULT_TIMEOUT_SEC):
    ok, reason = validate_url(url, policy=policy, resolve_dns=True)
    if not ok:
        raise ValueError(reason)

    opener = urllib.request.build_opener(SafeRedirectHandler(policy))
    req = urllib.request.Request(
        url,
        headers={
            "User-Agent": USER_AGENT,
            "Accept": "text/html,application/xhtml+xml,text/plain,application/json;q=0.9,*/*;q=0.5",
            "Accept-Language": "en-US,en;q=0.8",
        },
        method="GET",
    )
    with opener.open(req, timeout=timeout) as resp:
        final_url = resp.geturl()
        raw = resp.read(MAX_DOWNLOAD_BYTES + 1)
        truncated_bytes = len(raw) > MAX_DOWNLOAD_BYTES
        if truncated_bytes:
            raw = raw[:MAX_DOWNLOAD_BYTES]
        charset = resp.headers.get_content_charset() or "utf-8"
        text = raw.decode(charset, errors="replace")
        return final_url, text, truncated_bytes


class TextExtractor(HTMLParser):
    SKIP_TAGS = {"script", "style", "nav", "noscript", "svg", "footer", "iframe", "template"}
    BLOCK_TAGS = {"p", "div", "section", "article", "h1", "h2", "h3", "h4", "h5", "h6", "li", "br", "tr", "pre"}

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.skip_depth = 0
        self.in_title = False
        self.title_parts = []
        self.parts = []

    def handle_starttag(self, tag, attrs):
        t = tag.lower()
        if t in self.SKIP_TAGS:
            self.skip_depth += 1
        elif t == "title":
            self.in_title = True
        elif self.skip_depth == 0 and t in self.BLOCK_TAGS:
            self.parts.append("\n")

    def handle_endtag(self, tag):
        t = tag.lower()
        if t in self.SKIP_TAGS and self.skip_depth > 0:
            self.skip_depth -= 1
        elif t == "title":
            self.in_title = False
        elif self.skip_depth == 0 and t in self.BLOCK_TAGS:
            self.parts.append("\n")

    def handle_data(self, data):
        if self.in_title:
            self.title_parts.append(data)
        elif self.skip_depth == 0:
            self.parts.append(data)

    def get_title(self):
        return re.sub(r"\s+", " ", "".join(self.title_parts)).strip()

    def get_text(self):
        raw = "".join(self.parts)
        lines = [re.sub(r"[ \t\r]+", " ", ln).strip() for ln in raw.splitlines()]
        clean = [ln for ln in lines if ln]
        return "\n".join(clean)


class DuckDuckGoHtmlParser(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.results = []
        self._in_title = False
        self._in_snippet = False
        self._cur_href = ""
        self._cur_title = []
        self._cur_snippet = []

    def handle_starttag(self, tag, attrs):
        t = tag.lower()
        attr_map = dict(attrs)
        cls = (attr_map.get("class") or "").split()
        if t == "a" and "result__a" in cls:
            self._in_title = True
            self._cur_href = attr_map.get("href") or ""
            self._cur_title = []
        elif (t in ("a", "div", "span")) and "result__snippet" in cls:
            self._in_snippet = True
            self._cur_snippet = []

    def handle_endtag(self, tag):
        t = tag.lower()
        if t == "a" and self._in_title:
            self._in_title = False
            title = re.sub(r"\s+", " ", "".join(self._cur_title)).strip()
            url = unwrap_ddg_url(self._cur_href)
            if title and url:
                self.results.append({"title": title, "url": url, "snippet": ""})
        elif self._in_snippet and t in ("a", "div", "span"):
            self._in_snippet = False
            snippet = re.sub(r"\s+", " ", "".join(self._cur_snippet)).strip()
            if self.results and not self.results[-1]["snippet"]:
                self.results[-1]["snippet"] = snippet

    def handle_data(self, data):
        if self._in_title:
            self._cur_title.append(data)
        elif self._in_snippet:
            self._cur_snippet.append(data)


def unwrap_ddg_url(href):
    if not href:
        return ""
    if href.startswith("//"):
        href = "https:" + href
    try:
        parsed = urllib.parse.urlparse(href)
        qs = urllib.parse.parse_qs(parsed.query)
        if "uddg" in qs and qs["uddg"]:
            return qs["uddg"][0]
    except Exception:
        pass
    return html.unescape(href)


def cmd_search(query, max_results, workspace):
    if not query or not query.strip():
        return {"ok": False, "error": "Search query cannot be empty."}
    policy = load_security_policy(workspace)
    # Allow duckduckgo.com for search queries even if allowed_domains is unset;
    # still enforce SSRF checks on DuckDuckGo itself.
    search_policy = {"allowed_domains": [], "blocked_domains": policy.get("blocked_domains", [])}
    url = "https://html.duckduckgo.com/html/?q=" + urllib.parse.quote_plus(query.strip())
    try:
        _, body, _ = safe_http_get(url, search_policy)
    except Exception as e:
        return {"ok": False, "error": f"Search request failed: {e}"}

    parser = DuckDuckGoHtmlParser()
    parser.feed(body)
    results = []
    for item in parser.results:
        ok, _ = validate_url(item["url"], policy=policy, resolve_dns=False)
        if ok:
            results.append(item)
        if len(results) >= max(1, min(max_results, 10)):
            break

    return {"ok": True, "query": query.strip(), "results": results}


def cmd_fetch(url, max_chars, workspace):
    policy = load_security_policy(workspace)
    try:
        final_url, body, truncated_bytes = safe_http_get(url, policy)
    except Exception as e:
        return {"ok": False, "url": url, "error": str(e)}

    ext = TextExtractor()
    ext.feed(body)
    title = ext.get_title()
    text = ext.get_text()
    cap = max(500, min(max_chars, 20000))
    truncated = truncated_bytes or (len(text) > cap)
    if len(text) > cap:
        text = text[:cap] + "\n...[truncated]"

    return {
        "ok": True,
        "url": final_url,
        "title": title,
        "text": text,
        "truncated": truncated,
    }


def cmd_self_test():
    """Offline self-test verifying SSRF, scheme, and domain policy blocks with ZERO network calls."""
    blocked_vectors = [
        "file:///etc/passwd",
        "file:///C:/Windows/win.ini",
        "ftp://example.com/secret.txt",
        "javascript:alert(1)",
        "http://127.0.0.1/",
        "http://127.0.0.1:8080/admin",
        "http://[::1]/",
        "http://192.168.1.1/",
        "http://10.0.0.1/",
        "http://172.16.0.5/",
        "http://169.254.169.254/latest/meta-data/",
        "http://localhost/",
        "http://localhost:11434/api/tags",
        "http://myrouter.local/",
    ]

    failures = []
    for vec in blocked_vectors:
        ok, reason = validate_url(vec, policy=None, resolve_dns=False)
        if ok:
            failures.append(f"FAILED TO BLOCK: {vec}")

    # Test domain blocklist / allowlist policy offline
    pol_block = {"allowed_domains": [], "blocked_domains": ["evil.example"]}
    ok_blk, _ = validate_url("https://sub.evil.example/page", policy=pol_block, resolve_dns=False)
    if ok_blk:
        failures.append("FAILED TO BLOCK domain policy blocked_domains")

    pol_allow = {"allowed_domains": ["docs.python.org"], "blocked_domains": []}
    ok_allow_good, _ = validate_url("https://docs.python.org/3/", policy=pol_allow, resolve_dns=False)
    ok_allow_bad, _ = validate_url("https://other.example.com/", policy=pol_allow, resolve_dns=False)
    if not ok_allow_good or ok_allow_bad:
        failures.append("FAILED domain policy allowed_domains check")

    if failures:
        print(json.dumps({"ok": False, "failures": failures}, indent=2))
        return 1

    print(
        json.dumps(
            {
                "ok": True,
                "blocked_vectors_verified": len(blocked_vectors),
                "policy_checks": "passed",
                "network_calls_made": 0,
            },
            indent=2,
        )
    )
    return 0


def main():
    ap = argparse.ArgumentParser(description="SkyAI isolated stdlib-only web helper")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_search = sub.add_parser("search", help="Search DuckDuckGo HTML")
    p_search.add_argument("query", help="Search query")
    p_search.add_argument("--max-results", type=int, default=5)
    p_search.add_argument("--workspace", default="")

    p_fetch = sub.add_parser("fetch", help="Fetch and clean readable text from a public URL")
    p_fetch.add_argument("url", help="Target URL (http/https public only)")
    p_fetch.add_argument("--max-chars", type=int, default=6000)
    p_fetch.add_argument("--workspace", default="")

    sub.add_parser("self-test", help="Run offline SSRF and policy self-test")

    args = ap.parse_args()
    if args.cmd == "self-test":
        sys.exit(cmd_self_test())
    elif args.cmd == "search":
        res = cmd_search(args.query, args.max_results, args.workspace)
        print(json.dumps(res, ensure_ascii=False))
        sys.exit(0 if res.get("ok") else 1)
    elif args.cmd == "fetch":
        res = cmd_fetch(args.url, args.max_chars, args.workspace)
        print(json.dumps(res, ensure_ascii=False))
        sys.exit(0 if res.get("ok") else 1)


if __name__ == "__main__":
    main()
