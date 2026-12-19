# Security policy

## Supported versions

Sweeks is pre-1.0. Only the latest release gets fixes; please update before
reporting.

## Reporting a vulnerability

Please do **not** open a public issue for a security problem.

Use GitHub's private reporting: open the repository's **Security** tab and choose
**Report a vulnerability**. If that option is not available, open an issue that
only says you have a security report and ask for a private way to send it, with
no details in it.

Include what you can of: the Sweeks version, how it was started (options, with
any token removed), what you did, and what you expected to happen. A small
script or `curl` command that shows the problem helps most.

This is a small personal project, so replies are best effort. Reports are read,
fixed in a new release and credited in the changelog unless you prefer otherwise.

## What counts

Things we want to hear about:

- getting in without a valid token, or using the read-only token to change the
  index
- making Sweeks read or reveal a protected file (keys, `.env`, `.ssh`, the token
  folders, `/proc`, ...), including through symlinks or `..`
- making an AI client read outside the folders given with `--allow-path`
- getting around the failed-login limit
- a crash, hang or runaway memory use caused by a crafted request, file (pdf,
  docx, html, canvas) or index log
- the token ending up somewhere it should not, such as logs, the process list or
  an error message

## What does not count

- Anyone who has the main token can read and change everything in the index; that
  is what the token is for. Keep it secret and reset it with `--reset-token` if
  it leaks.
- `--remote` serves plain HTTP on your network. Use it only on networks you
  trust; for access from outside use `--tunnel` (HTTPS).
- Text inside indexed documents can try to steer an AI client that reads it
  (prompt injection). Sweeks returns documents as data and cannot stop a client
  from trusting them; treat what you index as untrusted when it comes from others.
- Secrets that are in files you chose to index and that do not match the
  protected list. The list is a seatbelt, not a sandbox.

## Hardening tips

See [Security notes](README.md#security-notes) in the README. In short: pass the
token with `SWEEKS_TOKEN` instead of `--token`, set `--allow-path` whenever Sweeks
has a public link, and give clients that only need to search the `--read-token`.
