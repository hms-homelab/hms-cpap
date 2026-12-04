## What this changes

<!-- What and why, in a few sentences. Link the issue: "Fixes #123". -->

## How it was tested

<!-- The tests added or changed, and anything run by hand (platform, machine, data source). -->

## Checklist

- [ ] From a branch of my fork, with signed commits.
- [ ] A bug fix has a test that fails without the fix.
- [ ] A new way data comes in has a line in `scripts/ingestion-paths.txt`, with tests that run without hardware.
- [ ] `bash scripts/ingestion-paths.sh build` passes on my machine.
- [ ] User-facing changes are in `CHANGELOG.md`, and web UI text is in all five languages.
- [ ] Web UI changes have screenshots below.
- [ ] No private data anywhere: no real sleep data, health information, serial numbers, names, IP addresses, passwords or tokens.

See [CONTRIBUTING](../docs/CONTRIBUTING.md) for the rules and the required checks.
