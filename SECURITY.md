# Security policy

Druta is a hardware tuning tool. It runs with administrator rights and writes
GPU voltage, clock, memory-controller and regulator state on purpose. This
policy explains which problems we treat as security vulnerabilities, how to
report one privately, and where genuine builds come from.

## Supported versions

Security fixes are made against the latest stable release (`x.y.z`) of the
native C++ application. Older releases, diagnostic prereleases (a letter
suffix after `z`) and the deprecated Python frontend do not receive security
fixes; please reproduce the problem on the latest stable release before
reporting.

## Reporting a vulnerability

Please do not open a public issue, pull request or discussion for a suspected
vulnerability.

Use GitHub's private reporting form instead: open the repository's
**Security** tab and choose **Report a vulnerability**. Only the maintainers
can see the report.

A useful report includes:

- the Druta version and where the build was obtained;
- the Windows version, and whether the account is a standard user, an
  administrator with UAC, or the built-in Administrator;
- where Druta is installed (for example a folder on the Desktop or under
  `Program Files`);
- the GPU model, if the problem depends on hardware;
- the steps to reproduce, and what an attacker gains.

We aim to acknowledge a report within 7 days and to tell you whether we accept
it as a vulnerability within 14 days. Once a fix is released we publish an
advisory and credit the reporter unless they ask us not to. Please give us a
reasonable opportunity to release a fix before publishing details.

## What we treat as a vulnerability

The boundary Druta defends is the one between code that does not hold
administrator rights and code that does. Examples that are in scope:

- a program running without elevation gains administrator rights through
  Druta, its sign-in task, its recovery entries or the files they launch;
- a profile, I2C controller description or other file Druta reads causes code
  execution, or makes Druta write something other than what it displays and
  the user confirmed;
- a release published from this repository does not match its source or its
  published hashes.

## What is out of scope

- **Anything that already requires administrator rights.** An administrator
  can change the system and the hardware without Druta.
- **Hardware damage, instability or data loss from Druta's documented write
  paths.** These are risks of the tool, described in the README's
  safety section. A write guard that fails for an honest user is a bug and is
  welcome as an ordinary issue.
- **The consequences of enabling Windows test signing**, which is a
  machine-wide decision made by the operator.
- **Third-party components**: NVIDIA drivers and interfaces, and the separate
  `nvtune` helper and its kernel driver. Please report those to their own
  maintainers. A flaw in how Druta locates or launches a helper is in scope.
- **Modified or repackaged builds** obtained anywhere other than this
  repository.

## Official builds

Druta is free and is published only from this repository:
<https://github.com/Thermetery-Technology-Co-Limited/Druta>. A copy offered
for sale, or downloaded from another site, is not ours. Compare any build
against the hashes published with its release before running it elevated.
