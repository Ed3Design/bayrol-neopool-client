# Security Policy

## Reporting a Vulnerability

If you discover a security vulnerability in this firmware client — for example:

- a **buffer-handling flaw** in the HTTP response / chunked-transfer / JSON / HTML
  parsing path (`pool_client.c`) that could be triggered by a malicious or
  malformed gateway response,
- an **input-validation gap** that could lead to out-of-bounds reads/writes on
  the ESP32,
- a **resource-exhaustion** issue (unbounded allocation, socket leak) reachable
  from network input,

please **do not open a public GitHub issue**. Instead, report it privately:

- Open a [GitHub Security Advisory](https://github.com/Ed3Design/bayrol-neopool-client/security/advisories/new)
  — this opens a private channel between you and the maintainers.

We will:

1. Acknowledge receipt within 5 business days.
2. Investigate and provide an initial severity assessment within 10 business days.
3. Coordinate disclosure: agree on a fix timeline and credit you publicly once
   the fix is released (or anonymously if you prefer).

## In Scope

- Out-of-bounds reads/writes, integer overflows, or unbounded copies in the
  response-parsing code reachable from a network response.
- Socket / memory leaks reachable from repeated polling.
- Logic that could be tricked into connecting to or trusting an attacker-controlled
  endpoint without the operator's intent.

## Out of Scope

- Issues in ESP-IDF itself, `lwip`, or the bundled `cJSON` — report those upstream.
- Issues in the Tasmota firmware or the NeoPool plugin — report to those projects.
- Attacks that require an already-compromised local network where the attacker can
  already impersonate the gateway at the configured IP. (Operators are expected to
  run this on a trusted LAN; the client does not implement TLS or gateway
  authentication — see README.)
- Physical attacks requiring access to the ESP32 hardware.

## Note on Transport Security

This client talks plain HTTP/1.1 to a Tasmota gateway on the local network and
performs no TLS or gateway authentication. It is designed for a trusted LAN
segment. Do not expose the gateway or this client to an untrusted network.
