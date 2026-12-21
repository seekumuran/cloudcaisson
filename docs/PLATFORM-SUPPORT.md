# Platform Support Policy

## Supported platform

CloudCaisson is a Windows-only product.

- **Supported OS:** Windows 11, 64-bit.
- **Architecture:** x86-64.
- **Language/runtime:** native C++20; Python is used only by the documented development and model-training tools.
- **Primary build and release target:** Windows x86-64.

Linux and macOS are not supported product platforms. Builds or tests performed on those systems are development evidence only and do not establish a supported release target. WSL is not a supported deployment environment.

## Engineering principles

Windows-only does not mean platform engineering is exempt from portability or security discipline. CloudCaisson applies the relevant engineering practices across its codebase while validating shipped behaviour on the supported Windows target:

- **Secure software development:** threat modelling, defensive input handling, least privilege, memory-safety checks, and security-focused testing.
- **Supply-chain assurance:** pinned CI actions, dependency review, SBOM generation, signed release artifacts, and provenance verification.
- **Systems engineering:** explicit resource and lifecycle management, concurrency testing, failure handling, and measured performance.
- **AI/ML security:** protect model and data inputs, validate model artifacts, isolate privileged operations, and keep policy enforcement outside model-controlled decisions.
- **Architecture discipline:** keep platform-specific code behind narrow interfaces and document Windows API assumptions.

These practices are informed by the maintainer's professional study and Linux Foundation learning. They do **not** mean CloudCaisson is certified, endorsed, or audited by the Linux Foundation or any training provider.

## Support boundary

A release is considered supported only when its build, test, packaging, and verification path succeeds on the declared Windows target. Results from Linux or macOS CI must not be presented as evidence of supported product compatibility.

This policy describes the intended support boundary. CI, release packaging, installation guidance, and platform-specific implementation must be aligned with it in subsequent changes.
