# Postfix Docker Image

Docker Image for Full Featured Postfix Server

Best used as the MTA of https://github.com/mwaeckerlin/mailservice —
see that README for the full stack (dovecot, rspamd, clamav, redis,
postfixadmin, webmail) and all configuration knobs.

## Headless image

The image is headless: a small compiled `init` binary configures
postfix from the environment and execs the postfix `master` daemon in
container mode — no shell, no busybox, no perl, no package manager in
the shipped image. `init --healthcheck` TCP-probes the SMTP listener
on 127.0.0.1:25 and can be wired as a Docker healthcheck:

```yaml
healthcheck:
  test: ["CMD", "/usr/bin/init", "--healthcheck"]
```

Trade-off: the container starts as root — the postfix master needs it
to bind port 25 and manage the mail queue — and every postfix service
then drops privileges to the unprivileged `postfix` user per
master.cf. All master.cf services run with `chroot=n`: the classic
postfix chroot jail needs a populated jail directory maintained by the
shell-based `postfix-script`/`post-install` tooling that a headless
image cannot ship. The containment lost is small — the container image
itself contains no shell, no busybox and no perl to pivot to, which is
the stronger boundary.

## Environment variables

| Variable | Default | Description |
|----------|---------|-------------|
| `DOMAIN` | — | Mail domain (`mydomain`). |
| `HOSTNAME` | `$DOMAIN` | `myhostname`. |
| `HOSTROOT` | `$HOSTNAME` | Let's Encrypt cert directory name under `/etc/letsencrypt/live/`. |
| `DB_HOST` / `DB_NAME` / `DB_USER` / `DB_PASSWORD` | — | PostfixAdmin database for the virtual domain/mailbox/alias maps. |
| `RSPAMD` | — | Rspamd milter, `host` or `host:port` (default port 11332): DKIM sign/verify, DMARC, SPF, greylist, Bayes, antivirus. |
| `MYNETWORKS` | postfix default | Networks allowed to relay. |
| `RELAYHOST` | — | Relay all outbound mail through this host. |
| `DISABLE_DNSBL` | — | Set non-empty to drop the RBL lookups (test / offline stacks). |
| `MESSAGE_SIZE_LIMIT` | `107374182400` (100 GiB) | Max accepted message size in bytes, `0` = unlimited; `mailbox_size_limit` is pinned to the same value. High on purpose — a legitimate mail must never bounce on an artificial default. |
| `SMTP_HARD_ERROR_LIMIT` | `20` (postfix standard) | Hard SMTP protocol errors per session before disconnect. |
| `POSTFIX_TLS_LOGLEVEL` | `0` | TLS handshake logging (smtpd/smtp/lmtp). `2` = handshake debug — a diagnostics override for test stacks, never a production default. |
| `POSTFIX_ALLOW_CLEARTEXT_AUTH` | `no` | Only relevant when no TLS certificate is present: `no` disables SASL entirely (no login without TLS), `yes` deliberately offers SASL on the unencrypted channel — only for an isolated network that cannot have certificates. |
| `PROXY_PROTOCOL` | `no` | `yes` opens the PROXY ports 10025, 10587 and 10465 beside 25, 587 and 465 for a TCP load balancer such as HAProxy. See «PROXY protocol» below. |

TLS enables itself when `/etc/letsencrypt/live/$HOSTROOT/` contains
`fullchain.pem` + `privkey.pem`; SASL auth is then TLS-only
(`smtpd_tls_auth_only=yes`), so no password ever travels unencrypted.

**Trade-off — no certificate, no login:** without a certificate there
is no STARTTLS, so offering SASL would put passwords on the wire in
the clear. The image therefore disables SASL entirely in that case
(same behaviour as the sibling dovecot image, where a certless stack
has no usable login). A deliberately TLS-less deployment on an
isolated network can opt into cleartext auth with
`POSTFIX_ALLOW_CLEARTEXT_AUTH=yes` — the start-up log then carries a
clear warning. Pinned by the mailservice e2e test
`test_tls.py::test_smtp_auth_disabled_without_cert`.

**Trade-off — milter fail-open:** the rspamd milter is wired with
`milter_default_action=accept`: if the rspamd container is down, mail
is accepted without spam/virus scanning and outbound mail leaves
unsigned until rspamd is back. This follows the mailservice design
(«reliability over filtering» — a milter outage must never bounce or
drop legitimate mail); the alternative `tempfail` would defer all mail
for the duration of the outage. Operators who prefer that behaviour
can override `milter_default_action` via `postconf` in a derived
image.

**Input validation:** every environment value is whitelist-validated
at start-up before it is rendered into the postfix sql maps or fed to
`postconf` — a malformed value (embedded newline, stray shell/config
metacharacters, out-of-range number) aborts the start with a clear
`invalid <VAR>` error. Pinned by `tests/config-validation.sh`
(`npm test`).

## Ports

| Port | Service | Open |
|------|---------|------|
| 25 | MX, server-to-server mail, opportunistic STARTTLS | always |
| 587 | submission, STARTTLS and SASL required | always |
| 465 | submission with implicit TLS (smtps), SASL required | always |
| 10025 | port 25 behind a load balancer, PROXY header required | `PROXY_PROTOCOL=yes` |
| 10587 | port 587 behind a load balancer, PROXY header required | `PROXY_PROTOCOL=yes` |
| 10465 | port 465 behind a load balancer, PROXY header required | `PROXY_PROTOCOL=yes` |

## PROXY protocol

The ingress of a docker swarm replaces the client's address with an address of the ingress network ([moby/moby#25526](https://github.com/moby/moby/issues/25526)). Postfix then checks SPF, the blocklists, `mynetworks` and its connection limits against that address instead of the client's. A TCP load balancer such as HAProxy can hand on the real address in a PROXY header ([PROXY protocol](https://www.haproxy.org/download/2.9/doc/proxy-protocol.txt), version 1 or 2).

With `PROXY_PROTOCOL=yes` the image opens one more port beside each SMTP port, at the port number plus 10000. Each is a copy of its service in `master.cf` with `smtpd_upstream_proxy_protocol = haproxy`, so 10587 and 10465 keep every policy of 587 and 465. A connection to one of these ports must start with a PROXY header of version 1 or 2; postfix closes a connection without one before it sends a greeting. Postfix logs, checks and answers the client's address from the header. Ports 25, 587 and 465 stay as they are and accept no PROXY header, because the containers of the stack connect to them directly. The start-up log names the opened ports: `**** PROXY protocol listeners: 10025 (smtp), 10587 (submission), 10465 (smtps)`.

HAProxy forwards to these ports with `send-proxy-v2` (or `send-proxy` for version 1) on its `server` line:

```haproxy
backend smtp
    mode tcp
    server postfix postfix:10025 send-proxy-v2
```

**Security: the PROXY ports must stay unpublished.** Postfix has no list of trusted load balancers, so it believes the header of every connection on a PROXY port. Whoever reaches such a port can claim any client address: `127.0.0.1` from `mynetworks`, which skips the HELO, sender and recipient checks, or an address that no blocklist lists and that the SPF record of a forged sender domain permits. Publish only 25, 587 and 465, or only the load balancer's ports, and keep 10025, 10587 and 10465 reachable in the overlay network alone, where only the load balancer connects to them. The image leaves them out of `EXPOSE`, so `docker run -P` does not publish them.

Pinned by `tests/proxy-protocol.sh` (`npm test`): a header of version 1 and one of version 2 on 10025, and version 1 on 10587 and 10465, each with a client address that differs from the real source, and the log shows that address in its `connect from` line; a connection without a header gets no greeting on 10025 and 10587; port 25 still greets without a header; with the default `PROXY_PROTOCOL=no` none of the three ports is configured or answers.

## Volumes

- **`/var/mail/domains`** — the mailboxes (delivered via dovecot LMTP
  in the mailservice stack).
- **`/var/spool/postfix`** — the mail queue. **Must be a named
  volume**: postfix answers `250 Ok` as soon as a mail is safely
  written (fsync) into the queue — from that moment the server owns
  delivery and the sender never retries. A deferred mail (receiver
  greylisting, next hop briefly down) can sit here for hours or days;
  without the volume, every container recreate or image update
  silently destroys accepted-but-undelivered mail. Pinned by
  `tests/compose-contract.sh` in the mailservice stack.

SPF is verified by rspamd's SPF module. The perl-based
`postfix-policyd-spf-perl` (and its `CHECK_SPF` knob) was removed with
the headless image — it duplicated rspamd's verdict and was
auto-disabled whenever `RSPAMD` was set.
