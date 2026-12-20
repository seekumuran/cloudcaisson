# Security Policy

## Supported versions

Security fixes are developed against the latest version on the `main` branch. The latest published release is the preferred version for security reports. Older releases are not guaranteed to receive fixes.

## Reporting a vulnerability

Please do not report suspected vulnerabilities in public issues, discussions, pull requests, or social media.

Use GitHub's **Report a vulnerability** feature in the repository's Security tab to submit a private vulnerability report, if it is enabled.

If private vulnerability reporting is unavailable, contact the repository maintainer privately through the contact options on the maintainer's GitHub profile and request a secure channel before sharing technical details. Do not include exploit code or sensitive details in a public issue.

Please include, where possible:

- Affected version, commit, component, and deployment configuration.
- Impact and realistic attack prerequisites.
- Reproduction steps or a minimal proof of concept.
- Logs or crash traces with credentials, tokens, personal data, and proprietary data removed.
- Any suggested mitigation.

## Response process

Reports will be acknowledged as soon as reasonably practical. The maintainer will assess severity, reproduce the issue, determine affected versions, and coordinate a fix and disclosure timeline with the reporter.

Please allow time for investigation and remediation before public disclosure. There is no bug-bounty programme or guaranteed response-time SLA at this time.

## Scope

The scope includes CloudCaisson source code, build and release workflows, protocol implementations, storage and recovery, policy enforcement, cryptographic components, and official release artifacts.

Third-party services, dependencies, and infrastructure outside this repository's control should be reported to their respective maintainers as well.
