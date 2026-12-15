# Support email and public issues

`support@chudware.com` is private. Cloudflare Email Routing handles the domain's mail, and
the address must only route to a private mailbox. Nothing creates a public issue automatically, because reports can
hold names, customer designs and credentials.

To turn a report into an issue:

1. Save the message as an `.eml` file outside the repository (Gmail: **Show original →
   Download original**).
2. Run `python scripts/support_issue.py draft message.eml`. This works offline. It reads
   the plain-text body only, removes common private details and writes a draft to
   `~/.chudware-support/`. Attachments, sender details and quoted replies are left out.
3. Read the whole draft. Automatic redaction misses things, so rewrite it as a minimal
   report that uses a sample model. Ask the sender before including anything that could
   identify them or their work. Then set the first line to `Reviewed: yes`.
4. Run `python scripts/support_issue.py publish <draft>`. It shows the exact public text,
   stops if it still finds private details, and posts only after you type `publish`.
5. Delete the `.eml` file and the draft.

Keep these in email: security reports (use a private advisory), privacy requests, and
anything that cannot be described without confidential details. Reports about
inappropriate AI output also arrive here. Reply to the sender, then change the prompt,
the default model or the provider guidance where needed.
