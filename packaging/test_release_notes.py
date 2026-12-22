"""Release notes put highlights first and fold the pull-request list away."""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import release_notes as tool  # noqa: E402

REPO = "Chudware-Foundation/Chudware"
SHA = "3edc1f8e5e51216a49ef2d326fe6b3b156af9edc"
GENERATED = f"""## What's Changed
* Faster cold opens by @a in https://github.com/{REPO}/pull/352
* Let the Windows gate run on self-hosted runners by @a in https://github.com/{REPO}/pull/337

## New Contributors
* @b made their first contribution in https://github.com/{REPO}/pull/337

**Full Changelog**: https://github.com/{REPO}/compare/v0.3.4...v0.3.5
"""


def test_collapse_keeps_every_line_and_the_changelog_link_outside():
    text, prs = tool.collapse_changelog(GENERATED)
    assert prs == [352, 337]
    assert text.startswith("<details><summary>What's changed (2 pull requests)</summary>\n\n")
    before, after = text.split("</details>")
    assert "pull/352" in before and "## New Contributors" in before
    assert after.strip().startswith("**Full Changelog**")


def test_collapse_leaves_text_without_a_list_alone():
    assert tool.collapse_changelog("**Full Changelog**: x") == ("**Full Changelog**: x", [])


def test_release_note_reads_the_template_section():
    body = "## Summary\n\nstuff\n\n## Release note\n\n<!-- hint -->\n- Opens big assemblies faster.\n\n## Testing\n"
    assert tool.release_note(body) == "Opens big assemblies faster."
    assert tool.release_note("## Release note\n\nNone\n") is None
    assert tool.release_note("## Summary\n\nno note\n") is None


def test_ui_images_only_takes_pinned_links_from_this_repo():
    good = f"![before](https://raw.githubusercontent.com/{REPO}/{SHA}/topic/before.png)"
    body = f"{good}\n{good}\n![x](https://raw.githubusercontent.com/{REPO}/pr-media/topic/a.png)\n![y](https://example.com/a.png)"
    assert tool.ui_images(body, REPO) == [good]


def test_build_orders_highlights_header_ui_then_list():
    img = f"![after](https://raw.githubusercontent.com/{REPO}/{SHA}/topic/after.png)"
    prs = {352: ("Faster cold opens", f"## Release note\nParts open faster.\n## Screenshots\n{img}"),
           337: ("Windows gate", "## Release note\nNone\n")}
    notes = tool.build("## Downloads\n\nVerify a download with x.", GENERATED, prs, REPO)
    assert notes.index("## Highlights") < notes.index("## Downloads") < notes.index("UI changes")
    assert notes.index("UI changes") < notes.index("What's changed (2 pull requests)")
    assert "- Parts open faster." in notes and "Windows gate" not in notes.split("<details><summary>What")[0]
    assert img in notes


def test_build_without_notes_or_images_has_no_empty_sections():
    notes = tool.build("## Downloads", GENERATED, {352: ("a", ""), 337: ("b", "")}, REPO)
    assert "Highlights" not in notes and "UI changes" not in notes
