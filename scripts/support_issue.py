#!/usr/bin/env python3
"""Turn a private support email into a public GitHub issue, with a person in between.

  python scripts/support_issue.py draft message.eml   # redact into a local draft
  python scripts/support_issue.py publish draft.md    # after editing and approving it

Drafting never uses the network. It reads the plain-text body only: addresses, other
headers, HTML, attachments and quoted replies are left out. Automatic redaction misses
things, so nothing is published until a person has read the draft, set "Reviewed: yes"
and confirmed the exact text.
"""
from __future__ import annotations

import argparse
from email import message_from_bytes, policy
from email.utils import getaddresses
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from services.agent.redaction import RedactionMap, scrub_text  # noqa: E402

REPOSITORY = "Chudware-Foundation/Chudware"
DRAFTS = Path.home() / ".chudware-support"
# Order matters: whole secrets and paths go before the shorter patterns inside them.
PRIVATE = [
    ("private key", r"-----BEGIN [^-]*PRIVATE KEY-----.*?(?:-----END [^-]*PRIVATE KEY-----|\Z)"),
    ("credential", r"\b(?:sk|pk|gh[oprsu]|github_pat|xox[abprs]|AKIA|AIza|ya29|eyJ)[-_.A-Za-z0-9]{12,}"),
    ("credential", r"(?i)\b(?:authorization|api[ _-]?key|token|secret|password|passwd|pwd)\b"
                   r"\s*(?::|=|\bis\b)\s*(?:bearer\s+)?\S+"),
    ("link", r"(?i)\b(?:https?|ftp|file)://\S+"),
    ("email", r"[\w.+-]+@[\w-]+(?:\.[\w-]+)+"),
    ("path", r"(?i)(?:\b[a-z]:[\\/]|\\\\)[^\r\n\"'<>|]+"),
    ("path", r"(?<![\w/])/(?:home|Users|mnt|media|srv|root)/[^\r\n\"'<>|]+"),
    ("IP address", r"\b\d{1,3}(?:\.\d{1,3}){3}\b"),
    ("phone", r"(?<![\w.])\+?\(?\d{3}\)?[ .-]\d{3}[ .-]\d{4}\b"),
    ("long identifier", r"\b(?=[A-Za-z0-9_-]*\d)[A-Za-z0-9_-]{28,}\b"),
]
QUOTE = re.compile(r"(?m)^(?:>.*|On .{5,200}wrote:\s*$|-+ ?Original Message ?-+.*|-- ?$)")


def redact(text: str, names: list[str] = ()) -> str:
    for label, pattern in PRIVATE:
        text = re.sub(pattern, f"[{label} removed]", text, flags=re.DOTALL if "KEY" in pattern else 0)
    for name in names:
        text = re.sub(rf"(?i)\b{re.escape(name)}\b", "[name removed]", text)
    # Dimensions, materials and part numbers can identify a customer's design.
    return scrub_text(text, RedactionMap())


def make_draft(raw: bytes) -> str:
    message = message_from_bytes(raw, policy=policy.default)
    body = message.get_body(preferencelist=("plain",))
    if body is None:
        raise ValueError("No plain-text body. Summarise the report in a new .txt email instead.")
    text = body.get_content()
    quoted = QUOTE.search(text)
    if quoted:
        text = text[:quoted.start()]
    # An empty string makes getaddresses() reject the whole list, so pass present headers only.
    people = getaddresses([str(message[h]) for h in ("From", "To", "Cc", "Reply-To") if message[h]])
    names = sorted({word for name, address in people if not address.endswith("@chudware.com")
                    for word in re.findall(r"[^\W\d_]{3,}", name)}, key=len, reverse=True)
    title = redact(str(message.get("Subject", "")).replace("\n", " "), names).strip()
    return (f"Reviewed: no\nTitle: {title or 'Support report'}\n\n"
            f"{redact(text, names).strip()}\n\n"
            "_Reported by email. Edited to remove private information._\n")


def read_approved(draft: str) -> tuple[str, str]:
    head, _, body = draft.replace("\r\n", "\n").partition("\n\n")
    fields = dict(line.split(": ", 1) for line in head.splitlines() if ": " in line)
    if fields.get("Reviewed", "").strip().lower() != "yes":
        raise ValueError('Read the whole draft, then change the first line to "Reviewed: yes".')
    title, body = fields.get("Title", "").strip(), body.strip()
    if not title or not body:
        raise ValueError("The draft needs a title and a body.")
    for label, pattern in PRIVATE:
        # Links are fine once a person has approved them. The rest never belong in an issue.
        if label != "link" and re.search(pattern, f"{title}\n{body}"):
            raise ValueError(f"The draft still contains what looks like a {label}.")
    return title, body


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=("draft", "publish"))
    parser.add_argument("file", type=Path)
    args = parser.parse_args()
    try:
        if args.action == "draft":
            draft = make_draft(args.file.read_bytes())
            DRAFTS.mkdir(mode=0o700, exist_ok=True)
            fd, path = tempfile.mkstemp(prefix="issue-", suffix=".md", dir=DRAFTS)
            with os.fdopen(fd, "w", encoding="utf-8") as stream:
                stream.write(draft)
            print(f"Private draft: {path}\nEdit it, then run the publish action.")
            return 0
        title, body = read_approved(args.file.read_text("utf-8"))
        print(f"PUBLIC issue in {REPOSITORY}\n\n{title}\n\n{body}\n")
        if input('Type "publish" to post exactly this text: ').strip() != "publish":
            print("Nothing was posted.")
            return 1
        return subprocess.run(["gh", "issue", "create", "--repo", REPOSITORY, "--title", title,
                               "--body-file", "-"], input=body, encoding="utf-8").returncode
    except ValueError as error:
        print(error, file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
