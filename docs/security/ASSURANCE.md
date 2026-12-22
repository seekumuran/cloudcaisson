# CloudCaisson Security Assurance

**Status:** Initial repository baseline; controls in this document are not a security certification.

This document records the security engineering programme for CloudCaisson. It distinguishes implemented controls from controls that are planned, externally configured, or not yet independently verified.

## Assurance principles

1. Every security claim must identify its scope, assumptions, and evidence.
2. Tests demonstrate the properties they exercise; they do not prove the absence of all vulnerabilities.
3. Security-sensitive workflows use least-privilege permissions and immutable action references.
4. Dependencies and release artifacts must be traceable to reviewed source and build workflows.
5. Demo data and credentials are generated locally and must not be committed.
6. Exceptions and residual risks are documented rather than silently treated as passing controls.

## Repository security controls

### OpenSSF Scorecard

The workflow at `.github/workflows/scorecard.yml` runs on default-branch pushes, weekly, and when branch-protection rules change. It publishes SARIF results to GitHub code scanning and publishes the Scorecard result for this public project. Scorecard is a measurement of repository practices, not a certification.

### Secure development

Security-sensitive changes should include a stated security requirement and trust boundary, input and size validation, authorization checks at the point of use, negative tests, sanitizer/fuzz/property-based coverage where appropriate, and review of error handling, logging, secret lifetime, and concurrency behavior.

### Supply-chain assurance

The CI dependency archives are SHA-256 verified in CMake. This does not establish the provenance of the compiler, runner image, downloaded toolchain installers, or release binaries.

The release workflow at `.github/workflows/release.yml` targets the supported Windows 11 x86-64 product platform. It runs the Windows ASan/UBSan test suite, builds the Release CLI, packages and smoke-tests a Windows ZIP with required non-system runtime DLLs, generates an SPDX JSON source SBOM and SHA-256 checksums, signs the ZIP, SBOM, and checksum manifest with keyless Sigstore, and creates GitHub build-provenance attestations for the ZIP and SBOM. It publishes a draft release for maintainer review.

The workflow's presence is implementation evidence, not proof that a particular release has completed successfully. End-to-end release assurance requires a successful version-tagged run, inspection of the generated assets, and independent verification of checksums, signatures, and attestations. The SBOM is a source-tree inventory and does not claim to enumerate every runtime DLL, operating-system library, or toolchain component.

See [Release Verification](RELEASE-VERIFICATION.md) for exact verification commands and expected identity constraints.

## Release gates

A release must not be published until:

- CI and release build checks pass.
- Security and dependency findings are triaged.
- The source SBOM is present and reviewed.
- Sigstore signatures verify against the expected workflow identity and GitHub OIDC issuer.
- Provenance verifies and identifies the expected repository, tag, commit, and workflow.
- Release notes identify supported platforms and known limitations.
- A clean environment can verify the downloaded artifact.

## Evidence record

For each assurance claim, record its scope, assumptions, exact commit and tool versions, verification command/workflow run, result, retained evidence, and residual risk.

Do not use an aggregate test count or Scorecard score as a substitute for this evidence.
