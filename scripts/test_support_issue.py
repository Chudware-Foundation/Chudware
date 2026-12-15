from email.message import EmailMessage

import pytest

from scripts import support_issue


@pytest.fixture
def email():
    message = EmailMessage()
    message["From"] = "Dana Example <dana@customer.example>"
    message["To"] = "support@chudware.com"
    message["Subject"] = "Crash for Dana in fillet"
    message.set_content(
        "Hi, Dana here. Filleting an edge crashes the app.\n"
        "File: C:\\Users\\dana\\Secret Project\\pump housing.step\n"
        "Log at /home/dana/pump.log from 10.1.2.3, call (205) 555-0100\n"
        "api_key=sk-abcdefghijklmnop1234 see https://customer.example/private\n\n"
        "On Mon, 14 Dec 2026, Support wrote:\n> earlier private thread\n"
    )
    message.add_attachment(b"CUSTOMER GEOMETRY", maintype="model", subtype="step",
                           filename="customer-part.step")
    return message.as_bytes()


def test_draft_leaves_out_private_details(email):
    draft = support_issue.make_draft(email)
    for private in ("dana", "customer", "secret project", "pump", "10.1.2.3", "555-0100",
                    "sk-abc", "earlier private thread", "geometry"):
        assert private not in draft.lower()
    assert "Filleting an edge crashes the app." in draft
    assert draft.startswith("Reviewed: no\n")


def test_only_reviewed_clean_drafts_can_be_published(email):
    draft = support_issue.make_draft(email)
    with pytest.raises(ValueError, match="Reviewed: yes"):
        support_issue.read_approved(draft)
    approved = draft.replace("Reviewed: no", "Reviewed: yes")
    title, body = support_issue.read_approved(approved)
    assert title and "Filleting" in body
    with pytest.raises(ValueError, match="email"):
        support_issue.read_approved(approved + "\nContact dana@customer.example")


def test_html_only_mail_is_refused():
    message = EmailMessage()
    message.set_content("<p>hello</p>", subtype="html")
    with pytest.raises(ValueError, match="plain-text"):
        support_issue.make_draft(message.as_bytes())


def test_declining_the_prompt_posts_nothing(tmp_path, monkeypatch):
    draft = tmp_path / "draft.md"
    draft.write_text("Reviewed: yes\nTitle: Fillet crash\n\nSteps", "utf-8")
    monkeypatch.setattr("sys.argv", ["support_issue.py", "publish", str(draft)])
    monkeypatch.setattr("builtins.input", lambda _: "no")
    monkeypatch.setattr(support_issue.subprocess, "run", lambda *a, **k: pytest.fail("posted"))
    assert support_issue.main() == 1
