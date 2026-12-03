# remote-exec-admin

`remote-exec-admin certs` creates and inspects the CA, broker, and daemon
certificates used by remote-exec-mcp. Run `remote-exec-admin certs --help`, or a
subcommand's `--help`, for the complete option reference. Existing certificate
files are protected from replacement unless you pass `--force`.

## Generate a bundle

```sh
remote-exec-admin certs dev-init --out-dir ./certs \
  --target builder-a \
  --san builder-a=dns:builder-a.example.com \
  --broker-san dns:broker.example.com
```

The bundle contains a CA, a broker certificate, one certificate per daemon, and
a manifest. The output includes configuration snippets. Broker and daemon
certificates each support both client and server roles, so direct and reverse
connections use the same pair for their owner.

New keys default to `ecdsa-p256`. `--key-algorithm` also accepts `ecdsa-p384`,
`rsa-2048`, `rsa-3072`, and `rsa-4096`. In `dev-init` this option selects the keys
for all leaves and a newly generated CA. Use `--ca-key-algorithm` to select a
different algorithm for that CA.

To create an entirely RSA bundle for a legacy C++ daemon using PolarSSL:

```sh
remote-exec-admin certs dev-init --out-dir ./rsa-certs \
  --target legacy-windows --key-algorithm rsa-2048 \
  --san legacy-windows=dns:legacy-windows.example.com \
  --broker-san dns:broker.example.com
```

This selects RSA for the CA and every leaf. It avoids the ECDSA certificate
compatibility issue in unpatched PolarSSL; see the
[C++ daemon guide](../remote-exec-daemon-cpp/README.md) for provider and platform
requirements. Generating an RSA leaf under an existing ECDSA CA does not produce
an entirely RSA certificate chain.

The CA defaults to 3650 days and leaves to 365 days. `dev-init` accepts
`--ca-validity-days` and `--validity-days`; `init-ca` and the two `issue-*`
commands use `--validity-days` for the certificate they create. Values must be
positive. A requested leaf lifetime is capped at its issuer's expiration, so it
may be shorter than the requested number of days.

## Use an existing CA

```sh
remote-exec-admin certs dev-init --out-dir ./new-leaves \
  --target builder-b --reuse-ca-from-dir ./certs
```

Alternatively supply both `--reuse-ca-cert-pem` and `--reuse-ca-key-pem`.
`--key-algorithm` selects only the new leaf keys when reusing a CA.
`--ca-key-algorithm` and `--ca-validity-days` conflict with CA reuse: the existing
CA's key and certificate validity cannot be changed by issuing new leaves.

For separate issuance:

```sh
remote-exec-admin certs init-ca --out-dir ./ca --validity-days 3650

remote-exec-admin certs issue-broker --out-dir ./broker \
  --ca-cert-pem ./ca/ca.pem --ca-key-pem ./ca/ca.key \
  --broker-id 00000000-0000-4000-8000-0000000000a1 \
  --san dns:broker.example.com --san ip:192.0.2.10

remote-exec-admin certs issue-daemon --out-dir ./daemon \
  --ca-cert-pem ./ca/ca.pem --ca-key-pem ./ca/ca.key \
  --target builder-a --daemon-id 00000000-0000-4000-8000-0000000000b1 \
  --san dns:builder-a.example.com
```

Broker `--san` and `dev-init --broker-san` accept repeated `dns:<name>` and
`ip:<address>` entries. Without them the broker CN becomes an endpoint SAN;
an IP literal is recognized as an IP SAN, otherwise it is a DNS SAN. The
reverse daemon configuration snippet chooses a DNS SAN without a wildcard
first, then an IP SAN, for `server_name`. If only wildcard DNS SANs are present,
the snippet includes an explicit placeholder: replace it with a concrete broker
hostname matching the wildcard. The CN is a fallback for manifests written
before broker SANs were recorded. Daemon SAN defaults remain `localhost` and
`127.0.0.1`.

## Re-sign an owner and reuse its private key

Broker and daemon IDs are stable owner identities encoded in URI SANs. To renew
an owner or change its DNS/IP names, supply the **same ID** from the existing
manifest or configuration. Omitting an ID generates a new owner; a matching CN
or target name does not preserve that identity.

Principal IDs in certificates must be lowercase, hyphenated UUIDs. The admin
commands normalize UUID input before issuance and use that same ID in manifests
and configuration snippets. Externally issued certificates with non-UUID
principals must be reissued before using an identity policy.

```sh
remote-exec-admin certs issue-broker --out-dir ./renewed-broker \
  --ca-cert-pem ./ca/ca.pem --ca-key-pem ./ca/ca.key \
  --broker-id 00000000-0000-4000-8000-0000000000a1 \
  --key-pem ./broker/broker.key \
  --san dns:new-broker.example.com --validity-days 180

remote-exec-admin certs issue-daemon --out-dir ./renewed-daemon \
  --ca-cert-pem ./ca/ca.pem --ca-key-pem ./ca/ca.key \
  --target builder-a --daemon-id 00000000-0000-4000-8000-0000000000b1 \
  --key-pem ./daemon/builder-a.key --san dns:new-builder.example.com
```

`init-ca` and `issue-*` accept an unencrypted **PKCS#8 PEM** private key with
`--key-pem`; encrypted PEM, PKCS#1 RSA PEM, and SEC1 EC PEM are not accepted.
`--key-pem` conflicts with an explicit `--key-algorithm`: a reused key already
determines its algorithm. Issuing a leaf with a reused key requires an explicit
`--broker-id` or `--daemon-id` to avoid silently assigning that key to a new
owner. `init-ca` needs no owner ID. `dev-init` does not reuse leaf private keys.

A reissued certificate has a new serial number and fingerprint even when its
key and owner ID stay the same. Update any exact certificate pins, including
`pinned_client_cert_pem`, when deploying it. Keep expected broker/daemon IDs
unchanged when preserving the same owner.

## Inspect certificates

```sh
remote-exec-admin certs inspect --cert-pem ./broker/broker.pem
remote-exec-admin certs inspect --cert-pem ./broker/broker.pem \
  --key-pem ./broker/broker.key --json
```

Inspection displays subject, issuer, serial number, validity timestamps and
current validity, CA status, public-key description, certificate signature
algorithm, SANs, and the SHA-256
certificate fingerprint. `--json` emits these as structured fields. Supplying a
key checks that it matches; a mismatch returns an error. Inspection never writes
certificate or key files and never prints the private key. It describes a
certificate and optional key match; it does not verify a complete trust chain
or replace a TLS connection check.
