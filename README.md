# Postfix Docker Image

Docker Image for Full Featured Postfix Server

## What the server refuses before it accepts

Everything this image rejects at SMTP time is an environment variable, `yes` or `no`, so nothing a stack accepts has to be dropped later.

| Variable | Default | Description |
|----------|---------|-------------|
| `REJECT_SHOUTING_SUBJECT` | `yes` | Refuse a subject without a single lowercase letter. A MIME-encoded subject is exempt: postfix matches the raw header and never decodes RFC 2047, so no rule about letter case applies to base64. |
| `REJECT_SHOUTING_SUBJECT_TEXT` | `Subject does not seem to be reasonable, looks like SPAM` | The SMTP error text of the check above. |
| `REJECT_EMPTY_SUBJECT` | `yes` | Refuse a Subject header that carries nothing. |
| `REJECT_EMPTY_SUBJECT_TEXT` | `Empty subject not accepted, please specify a subject` | The SMTP error text of the check above. |
| `REJECT_UNKNOWN_SENDER_DOMAIN` | `yes` | Refuse a sender whose domain has neither an A nor an MX record: nobody could answer his mail. While the resolver itself is unreachable postfix answers `450`, so a DNS outage defers the mail instead of rejecting it. |
| `REJECT_MULTI_RECIPIENT_BOUNCE` | `yes` | Refuse a bounce (`<>` as envelope sender) that names more than one recipient. A real bounce carries exactly one. |
| `REJECT_UNLISTED_RECIPIENT` | `yes` | Refuse a recipient the domain does not know at SMTP time instead of accepting the mail and bouncing it afterwards. |
| `SMTPD_DELAY_REJECT` | `yes` | Report a rejection after `RCPT TO` rather than at the command that caused it, so the log carries the sender and the recipient of every refused mail. |
| `DISABLE_VRFY_COMMAND` | `yes` | Answer `VRFY` with an error: the command tells a stranger which addresses exist. |
| `REJECT_UNKNOWN_REVERSE_CLIENT_HOSTNAME` | `no` | Refuse a client whose IP address has no reverse record. Off by default: a provider without a `PTR` record still sends legitimate mail, and the big providers accept him too. |
| `REJECT_UNKNOWN_CLIENT_HOSTNAME` | `no` | The same, and also demanding that the reverse name resolves back to the address. Off by default for the same reason, and it refuses more. |
| `REJECT_EMPTY_SENDER` | `no` | Refuse an empty envelope sender. Off by default: RFC 5321 gives a bounce an empty sender, so a stack that refuses it never learns that its own mail bounced. |
| `REJECT_EMPTY_SENDER_TEXT` | `Empty envelope sender not accepted` | The SMTP error text of the check above. |

Every envelope check stands in front of the blocklist lookups of its restriction list: a check on the envelope costs nothing, a blocklist lookup costs a DNS query, and postfix stops at the first check that rejects.

## Ports

| Port | Service | Open |
|------|---------|------|
| 25 | MX, server-to-server mail | always |
| 10025 | port 25 behind a load balancer, PROXY header required | `PROXY_PROTOCOL=yes` |

## PROXY protocol

| Variable | Default | Description |
|----------|---------|-------------|
| `PROXY_PROTOCOL` | `no` | `yes` opens the PROXY port 10025 beside 25 for a TCP load balancer such as HAProxy. Any other value stops the start with `invalid PROXY_PROTOCOL`. |

The ingress of a docker swarm replaces the client's address with an address of the ingress network ([moby/moby#25526](https://github.com/moby/moby/issues/25526)). Postfix then checks SPF, the blocklists, `mynetworks` and its connection limits against that address instead of the client's. A TCP load balancer such as HAProxy can hand on the real address in a PROXY header ([PROXY protocol](https://www.haproxy.org/download/2.9/doc/proxy-protocol.txt), version 1 or 2).

With `PROXY_PROTOCOL=yes` the image opens 10025 beside 25. This version line listens on 25 alone, so 10025 is its only PROXY port. It is a copy of the `smtp` service in `master.cf` with `smtpd_upstream_proxy_protocol = haproxy`. A connection to it must start with a PROXY header of version 1 or 2; postfix closes a connection without one before it sends a greeting. Postfix logs, checks and answers the client's address from the header. Port 25 stays as it is and accepts no PROXY header, because the containers of the stack connect to it directly. The start-up log names the opened port: `**** PROXY protocol listener: 10025 (smtp)`.

HAProxy forwards to this port with `send-proxy-v2` (or `send-proxy` for version 1) on its `server` line:

```haproxy
backend smtp
    mode tcp
    server postfix postfix:10025 send-proxy-v2
```

**Security: the PROXY port must stay unpublished.** Postfix has no list of trusted load balancers, so it believes the header of every connection on 10025. Whoever reaches the port can claim any client address: `127.0.0.1` from `mynetworks`, which skips the HELO, sender and recipient checks, or an address that no blocklist lists and that the SPF record of a forged sender domain permits. Publish only 25, or only the load balancer's ports, and keep 10025 reachable in the overlay network alone, where only the load balancer connects to it.

Pinned by `tests/proxy-protocol.sh` (`npm test`): a header of version 1 and one of version 2 on 10025, each with a client address that differs from the real source, and the log shows that address in its `connect from` line; a connection without a header gets no greeting; port 25 still greets without a header; with the default `PROXY_PROTOCOL=no` the port is not configured and does not answer; `PROXY_PROTOCOL=on` stops the start.
