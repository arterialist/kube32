# Security policy

## Supported versions

Only the latest release (`v0.1.0`) and the `main` branch receive security updates.

| Version | Supported |
| --- | --- |
| `main`, `v0.1.0` | Yes |

## Deployment model

The API server (port 6443) serves automatic self-signed ECDSA P-256 TLS multiplexed with plain HTTP (boards enable TLS automatically; `kube32-sim` enables it with `--tls`). Bearer-token authentication is available for the API server and is disabled by default (`K32_CMD:TOKEN:<token>`). The Ingress (port 80) serves plain HTTP. Run kube32 clusters on trusted networks only.

## Reporting a vulnerability

Do not report security vulnerabilities in public GitHub issues.

Report vulnerabilities privately through GitHub Security Advisories. Open the repository Security tab and select Report a vulnerability.

Include the following details in your report:

- Affected component and commit hash.
- Configuration required to trigger the issue.
- Steps or a minimal manifest to reproduce the issue.
- Impact of the vulnerability.

You will receive an initial response within 7 days.
