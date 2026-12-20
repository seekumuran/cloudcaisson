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

## Initial repository observations

| Area | Observed state | Follow-up |
|---|---|---|
| CI | Existing cross-platform C++ build and test workflow with ASan/UBSan and Linux TSan | Preserve coverage; harden workflow supply chain |
| CMake test dependencies | GoogleTest and Google Benchmark archives have SHA-256 verification | Keep hashes reviewed and updated with dependency changes |
| GitHub Actions references | Existing CI used mutable major-version tags | Pin references to reviewed full commit SHAs |
| Vulnerability disclosure | No repository SECURITY.md was present at baseline | Publish reporting policy |
| Dependency updates | No Dependabot configuration was present at baseline | Enable GitHub Actions and Python dependency update PRs |
| OpenSSF Scorecard | No repository Scorecard workflow was present at baseline | Run scheduled and default-branch analysis |
| Main branch protection | GitHub reported the main branch as unprotected at baseline | Configure repository rules / branch protection in GitHub settings |
| Release signing and provenance | No verified signed-release/provenance process established by this baseline review | Add Sigstore signing and build provenance in a separate change |
| SBOM | No release SBOM process established by this baseline review | Add SPDX or CycloneDX generation and publication |
| Demo state | NSE demo state and market-data files were tracked despite documentation and ignore rules saying they are local-only | Remove tracked generated data and rotate/regenerate demo credentials; assess history cleanup separately |

## Repository security controls

### OpenSSF Scorecard

The workflow at `.github/workflows/scorecard.yml` runs on default-branch pushes, weekly, and when branch-protection rules change. It publishes the SARIF result to GitHub code scanning and publishes the Scorecard result for the public project.

A Scorecard result is a measurement of repository practices, not a certification or a guarantee that the code is vulnerability-free. Review each finding for applicability and document any accepted exception.

### Secure development

Security-sensitive changes should include:

- A stated security requirement and relevant trust boundary.
- Input and size validation at trust boundaries.
- Explicit authorization checks at the point of use.
- Negative tests for unauthorized and malformed inputs.
- Sanitizer, fuzz, or property-based coverage where appropriate.
- Review of error handling, logging, secret lifetime, and concurrency behavior.

Threat models should be maintained alongside the affected subsystem design.

### Supply-chain assurance

The current CI dependency archives are verified with SHA-256 hashes in CMake. This does not by itself establish the provenance of the compiler, runner image, downloaded toolchain installers, or release binaries.

The release process will be extended to generate an SBOM, build provenance, and Sigstore signatures. Verification instructions must be published with each release.

## Release gates (target state)

A release is not considered assurance-complete until:

- Required CI jobs pass on the supported build matrix.
- Security scanning and dependency review findings are triaged.
- The release artifact has a machine-readable SBOM.
- Provenance identifies the source commit and trusted build workflow.
- The artifact signature and certificate identity verify successfully.
- The release notes identify known limitations and supported platforms.
- A clean environment can verify the published artifact without trusting the download location alone.

## Evidence record

For each assurance claim, record:

- Claim and scope.
- Threat model and assumptions.
- Verification command or workflow run.
- Exact commit and tool versions.
- Result and retained evidence.
- Known limitations and residual risk.

Do not use an aggregate test count or Scorecard score as a substitute for this evidence.
