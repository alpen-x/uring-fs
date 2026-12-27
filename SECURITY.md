# Security Policy

## Supported Versions

| Version | Supported |
| :--- | :--- |
| `1.7.x` | Yes (active maintenance & security patches) |
| `< 1.7.0` | No — please upgrade to `1.7.0` or later |

## Security Architecture & Defense-in-Depth

Because `uring-fs` interfaces directly with Linux `io_uring` via a native C++17 N-API addon, it enforces multiple layered hardening invariants:

- **`CVE-2024-22017` Credential-Change Guard:** Verifies `geteuid()` / `getegid()` before privileged/ring operations to prevent `io_uring` kernel worker credential-inheritance bugs after `process.setuid()` / `process.setgid()`.
- **5-Tier Kernel Opcode Allowlist (`IORING_REGISTER_RESTRICTIONS`):** Restricts every ring to the minimal filesystem opcode set supported by the running Linux kernel (`5.10`–`6.9+`).
- **VFS Path Confinement (`openat2`):** `*Beneath` APIs enforce `RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS` in kernel VFS with zero user-space `realpath` TOCTOU races.
- **CWE-158 NUL-Byte Rejection:** Rejects embedded NUL bytes directly at the C++ N-API boundary across all path entrypoints.
- **Binary & Supply-Chain Hygiene:** Static `liburing.a` linkage (zero runtime `liburing.so` dependency), Full RELRO (`BIND_NOW`), strict 2-symbol ELF export visibility (`napi_register_module_v1`, `node_api_module_get_api_version_v1`), and npm OIDC `--provenance` attestations.

## Container & Seccomp Guidance

Do **not** run production containers with `--security-opt seccomp=unconfined`. Use `npx uring-doctor` to inspect kernel/container readiness and generate least-privilege Docker Seccomp JSON or Kubernetes Security Profiles Operator (`SeccompProfile`) manifests.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for security vulnerabilities.

Email **alpenx.dev@gmail.com** with:
1. Affected `uring-fs` version, Node.js version, Linux kernel (`uname -r`), and libc (`glibc`/`musl`).
2. Minimal reproduction script or proof of concept.
3. Observed impact and any suggested remediation.

We acknowledge reports within **48 hours** and coordinate remediation and disclosure responsibly.
