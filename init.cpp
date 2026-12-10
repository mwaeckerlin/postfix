/**

postfix init: minimal, shell-free entrypoint for the mailservice
postfix container.

Follows the same three-stage / statically-linked / execv() pattern as
the sibling mwaeckerlin/rspamd and mwaeckerlin/clamav inits: parse env,
compose runtime config through postconf, exec the postfix master. The
runtime image contains no shell, no perl, no busybox.

Behaviour (port of the former start.sh, contract unchanged unless
noted):

  1. RSPAMD=host or host:port (default port 11332): merge the rspamd
     milter into smtpd_milters / non_smtpd_milters (append, keep any
     pre-existing milters, skip when already configured).
  2. TLS is enabled when /etc/letsencrypt/live/$HOSTROOT (fallback
     $HOSTNAME, then $DOMAIN) holds fullchain.pem + privkey.pem; SASL
     is then TLS-only (smtpd_tls_auth_only=yes). WITHOUT a certificate
     SASL is disabled entirely — no password ever travels unencrypted
     (stack invariant, see the mailservice README). A deliberately
     TLS-less deployment (isolated network) can opt into cleartext
     auth with POSTFIX_ALLOW_CLEARTEXT_AUTH=yes.
  3. The six /etc/postfix/sql/*.cf maps get the DB_USER / DB_PASSWORD /
     DB_HOST / DB_NAME credentials (idempotent rewrite: credentials
     first, the map's query last).
  4. DISABLE_DNSBL: drop the RBL lookups from the smtpd restrictions
     (test / offline stacks).
  5. MYNETWORKS, myhostname=${HOSTNAME:-$DOMAIN}, mydomain=$DOMAIN,
     RELAYHOST → relayhost=[..].
  6. Delivery-affecting limits from env — high, configurable defaults
     (MESSAGE_SIZE_LIMIT default 100 GiB, 0 = unlimited;
     mailbox_size_limit pinned to the same value;
     SMTP_HARD_ERROR_LIMIT default 20, the postfix standard).
  7. POSTFIX_TLS_LOGLEVEL (default 0 — production default; the e2e
     stack sets 2 for diagnosable handshake logs).
  8. PROXY_PROTOCOL=yes (default no) adds the listeners 10025, 10587
     and 10465: copies of smtp, submission and smtps that accept only
     connections with a PROXY header v1 or v2
     (smtpd_upstream_proxy_protocol=haproxy). Pinned by
     tests/proxy-protocol.sh.
  9. postsuper queue sanity, then exec master in init mode (-i) as
     PID 1. maillog_file=/dev/stdout keeps logs on stdout.
 10. Every env value is whitelist-validated before it is rendered into
     the sql map files or fed to postconf — a malformed value (a
     newline above all: config injection) aborts the start with a
     clear `invalid <VAR>` error. Pinned by tests/config-validation.sh.

Removed vs. v3.0 (headless): the perl-based postfix-policyd-spf-perl
and its CHECK_SPF knob. SPF verification is rspamd's SPF module — the
policy service duplicated the work and was auto-disabled whenever
RSPAMD was set.

Supports --healthcheck: TCP-probes the SMTP listener at 127.0.0.1:25.

*/

#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char *POSTCONF  = "/usr/sbin/postconf";
constexpr const char *POSTSUPER = "/usr/sbin/postsuper";
constexpr const char *MASTER    = "/usr/libexec/postfix/master";

constexpr const char *SQL_CONFIGS[] = {
    "/etc/postfix/sql/mysql_virtual_alias_domain_catchall_maps.cf",
    "/etc/postfix/sql/mysql_virtual_alias_domain_mailbox_maps.cf",
    "/etc/postfix/sql/mysql_virtual_alias_domain_maps.cf",
    "/etc/postfix/sql/mysql_virtual_alias_maps.cf",
    "/etc/postfix/sql/mysql_virtual_domains_maps.cf",
    "/etc/postfix/sql/mysql_virtual_mailbox_maps.cf",
};

std::string
env_or(const char *name, const std::string &fallback = {}) {
  const char *v = std::getenv(name);
  return (v && *v) ? std::string(v) : fallback;
}

// Every env value is rendered into the sql map files (plain key=value
// lines) or fed to `postconf -e`, so an unvalidated value — a newline
// above all — would inject arbitrary extra directives (config
// injection). Operator input is input: whitelist-validate each value
// class and refuse to start on anything malformed (pinned by
// tests/config-validation.sh).
[[noreturn]] void
die_invalid(const char *var, const std::string &value) {
  std::cerr << "**** ERROR: invalid " << var << " \"" << value
            << "\" — refusing to start" << std::endl;
  std::exit(1);
}

// Empty stays allowed: every knob is optional — validation constrains
// only what IS set.
void
check_chars(const char *var, const std::string &v, const std::string &extra) {
  for (char c : v)
    if (!std::isalnum(static_cast<unsigned char>(c)) &&
        extra.find(c) == std::string::npos)
      die_invalid(var, v);
}

// A secret must not be echoed back into the container log on error.
void
check_no_crlf_secret(const char *var, const std::string &v) {
  if (v.find_first_of("\r\n") != std::string::npos) {
    std::cerr << "**** ERROR: invalid " << var
              << " (value withheld) — refusing to start" << std::endl;
    std::exit(1);
  }
}

long
check_num(const char *var, const std::string &v, long min, long max) {
  if (v.empty() || v.size() > 15 ||
      v.find_first_not_of("0123456789") != std::string::npos)
    die_invalid(var, v);
  long n = std::atol(v.c_str());
  if (n < min || n > max) die_invalid(var, v);
  return n;
}

// Capture ONLY stdout — stderr stays on the container log. postconf
// prints deprecation warnings on stderr; mixing them into a captured
// `postconf -h` value (e.g. smtpd_milters) would feed multi-line
// garbage back into `postconf -e` — a fatal.
int
run_capture(const std::vector<const char *> &argv, std::string &out) {
  int pipefd[2];
  if (pipe(pipefd) < 0) throw std::runtime_error("pipe");
  pid_t pid = fork();
  if (pid < 0) throw std::runtime_error("fork");
  if (pid == 0) {
    close(pipefd[0]);
    dup2(pipefd[1], 1);
    close(pipefd[1]);
    std::vector<char *> a;
    for (auto *s : argv) a.push_back(const_cast<char *>(s));
    a.push_back(nullptr);
    execv(a[0], a.data());
    _exit(127);
  }
  close(pipefd[1]);
  char buf[4096];
  ssize_t n;
  while ((n = read(pipefd[0], buf, sizeof buf)) > 0) out.append(buf, n);
  close(pipefd[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void
postconf_set(const std::string &name, const std::string &value) {
  std::string out;
  const std::string assignment = name + "=" + value;
  if (run_capture({POSTCONF, "-e", assignment.c_str()}, out) != 0)
    throw std::runtime_error("postconf -e " + assignment + " failed: " + out);
}

std::string
postconf_get(const std::string &name) {
  std::string out;
  if (run_capture({POSTCONF, "-h", name.c_str()}, out) != 0)
    throw std::runtime_error("postconf -h " + name + " failed: " + out);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
    out.pop_back();
  return out;
}

std::string
with_default_port(std::string hostport, const std::string &port) {
  if (hostport.find(':') == std::string::npos) hostport += ":" + port;
  return hostport;
}

// Append the milter to smtpd_milters / non_smtpd_milters, keeping any
// pre-existing entries; skip when already configured.
void
add_milter(const std::string &addr) {
  const std::string inet = "inet:" + addr;
  const std::string cur = postconf_get("smtpd_milters");
  if (cur.find(inet) != std::string::npos) return;  // already configured
  if (cur.empty()) {
    postconf_set("smtpd_milters",     inet);
    postconf_set("non_smtpd_milters", inet);
  } else {
    postconf_set("smtpd_milters", cur + ", " + inet);
    const std::string cur_non = postconf_get("non_smtpd_milters");
    postconf_set("non_smtpd_milters",
                 cur_non.empty() ? inet : cur_non + ", " + inet);
  }
  postconf_set("milter_default_action", "accept");
  postconf_set("milter_protocol",       "6");
}

// Rewrite one sql map: DB credentials first, the map's `query` line
// last — same result as the previous start.sh sed pipeline, idempotent
// across container restarts.
void
write_sql_config(const fs::path &path,
                 const std::string &user, const std::string &password,
                 const std::string &host, const std::string &name) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot read " + path.string());
  std::string query;
  for (std::string line; std::getline(in, line); )
    if (line.rfind("query", 0) == 0) query = line;
  in.close();
  if (query.empty())
    throw std::runtime_error("no query line in " + path.string());

  std::ofstream out(path, std::ios::trunc);
  if (!out) throw std::runtime_error("cannot write " + path.string());
  out << "user     = " << user     << "\n"
      << "password = " << password << "\n"
      << "hosts    = " << host     << "\n"
      << "dbname   = " << name     << "\n"
      << query << "\n";
}

void
configure_tls(const std::string &certdomain) {
  const std::string live = "/etc/letsencrypt/live/" + certdomain;
  const bool require_tls = env_or("SMTPD_TLS_REQUIRED", "no") == "yes";
  if (fs::exists(live + "/fullchain.pem") &&
      fs::exists(live + "/privkey.pem")) {
    postconf_set("smtpd_tls_cert_file",       live + "/fullchain.pem");
    postconf_set("smtpd_tls_key_file",        live + "/privkey.pem");
    postconf_set("smtpd_use_tls",             "yes");
    // Opportunistic by default (may): a legacy peer without TLS 1.2
    // falls back to plaintext and the mail still arrives — RFC 7435,
    // delivery before filtering. SMTPD_TLS_REQUIRED=yes flips this to
    // `encrypt`: every inbound connection MUST negotiate TLS (and, via
    // smtpd_tls_mandatory_protocols=>=TLSv1.2, at least 1.2) or the
    // mail is rejected. That is deliberately RFC-3207-non-compliant for
    // a public MX (a peer without modern TLS can no longer deliver) —
    // fit for internal / closed / B2B ingresses. See README.
    postconf_set("smtpd_tls_security_level",  require_tls ? "encrypt" : "may");
    postconf_set("smtpd_tls_auth_only",       "yes");
    postconf_set("smtp_tls_note_starttls_offer", "yes");
    std::cerr << "**** Status: TLS configured for " << certdomain
              << " on " << live
              << (require_tls ? " (REQUIRED: non-TLS/<1.2 rejected)"
                              : " (opportunistic)")
              << std::endl;
  } else if (require_tls) {
    // Cannot enforce TLS without a certificate — fail fast rather than
    // silently accept cleartext while claiming to require encryption.
    throw std::runtime_error(
        "SMTPD_TLS_REQUIRED=yes but no certificate at " + live +
        " — cannot enforce TLS without a cert");
  } else if (env_or("POSTFIX_ALLOW_CLEARTEXT_AUTH", "no") == "yes") {
    // Deliberate operator opt-in for a TLS-less deployment (isolated
    // network): SASL stays enabled and passwords travel in the clear.
    postconf_set("smtpd_tls_auth_only", "no");
    std::cerr << "#### WARNING! Status: TLS NOT configured for "
              << certdomain << " on " << live
              << " — POSTFIX_ALLOW_CLEARTEXT_AUTH=yes: passwords travel"
              << " UNENCRYPTED" << std::endl;
  } else {
    // Stack invariant: passwords never travel unencrypted. No cert
    // means no STARTTLS, so offering SASL here would put credentials
    // on the wire in the clear — disable SASL instead (same behaviour
    // as dovecot: a stack without a certificate has no usable login).
    postconf_set("smtpd_sasl_auth_enable", "no");
    std::cerr << "#### WARNING! Status: TLS NOT configured for "
              << certdomain << " on " << live
              << " — SASL auth DISABLED (no login without TLS; set"
              << " POSTFIX_ALLOW_CLEARTEXT_AUTH=yes to deliberately"
              << " allow cleartext auth on an isolated network)"
              << std::endl;
  }
}

// PROXY_PROTOCOL=yes opens one more listener beside each SMTP port, at
// the port + 10000, for a TCP load balancer such as HAProxy that hands
// on the client's address in a PROXY header (v1 or v2). smtpd then logs,
// checks (SPF, blocklists, mynetworks, anvil) and answers the client's
// address instead of the balancer's. Each new listener is a copy of its
// master.cf entry, so 10587 and 10465 keep every policy of submission
// and smtps, plus smtpd_upstream_proxy_protocol=haproxy: a connection
// without a valid header gets no greeting and is closed. The existing
// ports stay as they are, without PROXY, for the containers that connect
// directly. Postfix has no list of trusted balancers, so whoever reaches
// a PROXY port can claim any address, 127.0.0.1 in mynetworks included,
// and pass the checks made against it: these ports must stay
// unpublished, reachable only by the balancer (see README).
void
configure_proxy_protocol(bool on) {
  if (!on) return;
  struct Listener { const char *service; const char *port; };
  static constexpr Listener LISTENERS[] = {
      {"smtp", "10025"}, {"submission", "10587"}, {"smtps", "10465"}};
  std::string opened;
  for (const auto &l : LISTENERS) {
    std::string entry;
    const std::string source = std::string(l.service) + "/inet";
    if (run_capture({POSTCONF, "-M", source.c_str()}, entry) != 0 ||
        entry.empty())
      throw std::runtime_error("master.cf has no " + source + " entry");
    while (!entry.empty() && (entry.back() == '\n' || entry.back() == '\r'))
      entry.pop_back();
    // `postconf -M` prints the entry on one line, the service name first
    const auto name_end = entry.find_first_of(" \t");
    if (name_end == std::string::npos)
      throw std::runtime_error("unexpected master.cf entry: " + entry);
    const std::string target = std::string(l.port) + "/inet";
    const std::string copy =
        target + "=" + l.port + entry.substr(name_end);
    std::string out;
    if (run_capture({POSTCONF, "-M", copy.c_str()}, out) != 0)
      throw std::runtime_error("postconf -M " + copy + " failed: " + out);
    const std::string proxy =
        target + "/smtpd_upstream_proxy_protocol=haproxy";
    if (run_capture({POSTCONF, "-P", proxy.c_str()}, out) != 0)
      throw std::runtime_error("postconf -P " + proxy + " failed: " + out);
    opened += (opened.empty() ? "" : ", ") + std::string(l.port) + " ("
              + l.service + ")";
  }
  std::cerr << "**** PROXY protocol listeners: " << opened << std::endl;
}

void
configure_limits() {
  const std::string size = env_or("MESSAGE_SIZE_LIMIT",    "107374182400");
  const std::string herr = env_or("SMTP_HARD_ERROR_LIMIT", "20");
  postconf_set("message_size_limit",     size);
  postconf_set("mailbox_size_limit",     size);
  postconf_set("smtpd_hard_error_limit", herr);
  std::cerr << "**** message_size_limit=" << size
            << ", smtpd_hard_error_limit=" << herr << std::endl;
}

[[noreturn]] void
exec_master() {
  std::string out;
  if (run_capture({POSTSUPER}, out) != 0)
    throw std::runtime_error("postsuper queue sanity failed: " + out);
  if (!out.empty()) std::cerr << out;

  if (getpid() == 1) {
    const char *argv[] = {"master", "-i", nullptr};
    execv(MASTER, const_cast<char *const *>(argv));
  } else {
    const char *argv[] = {"master", "-d", "-s", nullptr};
    execv(MASTER, const_cast<char *const *>(argv));
  }
  std::perror(MASTER);
  std::exit(1);
}

// --------------------------------------------------- healthcheck ----------

int
tcp_probe(const std::string &host, int port) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return 1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
  int rc = connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
  close(s);
  return rc == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char *argv[]) try {
  const std::string rspamd      = env_or("RSPAMD");
  const std::string domain      = env_or("DOMAIN");
  const std::string hostname    = env_or("HOSTNAME", domain);
  const std::string hostroot    = env_or("HOSTROOT", hostname);
  const std::string db_user     = env_or("DB_USER");
  const std::string db_password = env_or("DB_PASSWORD");
  const std::string db_host     = env_or("DB_HOST");
  const std::string db_name     = env_or("DB_NAME");
  const std::string mynetworks  = env_or("MYNETWORKS");
  const std::string relayhost   = env_or("RELAYHOST");
  const std::string cleartext   = env_or("POSTFIX_ALLOW_CLEARTEXT_AUTH", "no");

  // Validate every env value before it is rendered anywhere — also on
  // the --healthcheck path, so a misconfigured container reports
  // unhealthy instead of probing a listener that never came up.
  check_chars("RSPAMD",     rspamd,     ".-_:");
  check_chars("DOMAIN",     domain,     ".-");
  check_chars("HOSTNAME",   hostname,   ".-");
  check_chars("HOSTROOT",   hostroot,   ".-");   // no '/': path segment only
  check_chars("DB_USER",    db_user,    "._-");
  check_no_crlf_secret("DB_PASSWORD", db_password);
  check_chars("DB_HOST",    db_host,    ".-_:,");
  check_chars("DB_NAME",    db_name,    "._-");
  check_chars("MYNETWORKS", mynetworks, " ./:,[]!-");
  check_chars("RELAYHOST",  relayhost,  ".-_:");
  check_num("MESSAGE_SIZE_LIMIT",
            env_or("MESSAGE_SIZE_LIMIT", "107374182400"), 0, 999999999999999L);
  check_num("SMTP_HARD_ERROR_LIMIT",
            env_or("SMTP_HARD_ERROR_LIMIT", "20"), 1, 1000000);
  check_num("POSTFIX_TLS_LOGLEVEL",
            env_or("POSTFIX_TLS_LOGLEVEL", "0"), 0, 4);
  if (cleartext != "yes" && cleartext != "no")
    die_invalid("POSTFIX_ALLOW_CLEARTEXT_AUTH", cleartext);
  const std::string require_tls = env_or("SMTPD_TLS_REQUIRED", "no");
  if (require_tls != "yes" && require_tls != "no")
    die_invalid("SMTPD_TLS_REQUIRED", require_tls);
  const std::string proxy_protocol = env_or("PROXY_PROTOCOL", "no");
  if (proxy_protocol != "yes" && proxy_protocol != "no")
    die_invalid("PROXY_PROTOCOL", proxy_protocol);

  if (argc > 1 && std::string(argv[1]) == "--healthcheck")
    return tcp_probe("127.0.0.1", 25);

  // Rspamd milter — one single upstream that covers DKIM signing +
  // DKIM verify + DMARC + SPF + greylist + Bayes + ClamAV.
  if (!rspamd.empty()) {
    const std::string addr = with_default_port(rspamd, "11332");
    add_milter(addr);
    std::cerr << "**** Rspamd milter configured: " << addr << std::endl;
  }

  configure_tls(hostroot);

  for (const char *cfg : SQL_CONFIGS)
    write_sql_config(cfg, db_user, db_password, db_host, db_name);

  if (!env_or("DISABLE_DNSBL").empty()) {
    postconf_set("smtpd_client_restrictions",
        "permit_sasl_authenticated");
    postconf_set("smtpd_helo_restrictions",
        "permit_sasl_authenticated, permit_mynetworks, "
        "reject_non_fqdn_hostname, reject_unauth_pipelining");
    postconf_set("smtpd_recipient_restrictions",
        "permit_sasl_authenticated, permit_mynetworks, "
        "reject_unknown_recipient_domain, reject_non_fqdn_recipient, "
        "reject_unauth_pipelining");
    postconf_set("smtpd_relay_restrictions",
        "permit_sasl_authenticated, reject_unknown_recipient_domain, "
        "reject_non_fqdn_recipient, reject_unauth_pipelining, "
        "reject_unauth_destination");
    std::cerr << "**** DNSBL/RBL checks disabled" << std::endl;
  }

  if (!mynetworks.empty()) {
    postconf_set("mynetworks", mynetworks);
    std::cerr << "**** mynetworks restricted to " << mynetworks << std::endl;
  }

  postconf_set("myhostname", hostname);
  postconf_set("mydomain",   domain);

  configure_limits();
  configure_proxy_protocol(proxy_protocol == "yes");

  // TLS handshake logging: production default 0; diagnostics override
  // for test stacks (never bake a debug loglevel into the image).
  const std::string tls_loglevel = env_or("POSTFIX_TLS_LOGLEVEL", "0");
  postconf_set("smtpd_tls_loglevel", tls_loglevel);
  postconf_set("smtp_tls_loglevel",  tls_loglevel);
  postconf_set("lmtp_tls_loglevel",  tls_loglevel);

  if (!relayhost.empty()) {
    postconf_set("relayhost", "[" + relayhost + "]");
    std::cerr << "**** All outbound mail relayed through "
              << relayhost << std::endl;
  }

  std::cerr << "**** Starting postfix master for " << hostname << std::endl;
  exec_master();
} catch (const std::exception &e) {
  std::cerr << "EXCEPTION: " << e.what() << std::endl;
  return 1;
} catch (...) {
  std::cerr << "UNKNOWN ERROR" << std::endl;
  return 1;
}
