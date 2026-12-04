# Contributing to hms-cpap

Thank you for helping. This page is the whole set of rules: what a pull request needs before it can be merged, and how to check it on your own machine first.

## The rules

1. **Work in a fork.** Only maintainers can create branches in this repository. Fork it, work on a branch of your fork, and open the pull request against `master`.
2. **Sign your commits.** `master` accepts signed commits only (GPG, SSH or S/MIME). See GitHub's guide to [signing commits](https://docs.github.com/authentication/managing-commit-signature-verification/signing-commits).
3. **One approving review.** A maintainer reviews and merges. Force pushes and branch deletion on `master` are blocked.
4. **Every required check green.** A pull request from a fork runs CI once a maintainer approves the run. Required:
   - `build-and-test`: builds hms-cpap and runs the whole suite.
   - `linux-x86_64` and `windows-build`: the release builds.
   - `coverage`: unit test coverage of at least **80% of lines, over the whole repository**.
   - `ingestion-paths`: every way data comes in still works (below).

   The macOS build runs too, but it is not required: GitHub's macOS runners are sometimes not available.
5. **No private data.** Never commit real sleep data, health information, serial numbers, names, IP addresses, passwords or tokens, in code, tests, fixtures, logs or screenshots. Tests use made-up data. A fixture taken from a real card has its serial numbers and dates replaced.

## Ingestion paths

hms-cpap reads therapy data in many ways: Wi-Fi SD cards, a folder, an uploaded card, the Sleep Bridge, Bluetooth from several machines, oximeters, Garmin, myAir and more. [`scripts/ingestion-paths.txt`](../scripts/ingestion-paths.txt) lists every one of them with the tests that prove it.

The `ingestion-paths` check runs each group against SQLite, MariaDB and PostgreSQL. It fails when:

- any test in a group fails;
- not one test in a group actually ran (every test skipped, or the filter matched nothing);
- one of the three databases ran no database test at all.

A change that adds a new way in adds a line to that file, with tests that run without hardware (a recorded capture, a made-up card, a fake server).

## Build and test on your machine

```bash
git clone https://github.com/<you>/hms-cpap.git
cd hms-cpap
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
build/tests/run_tests                 # the whole suite (SQLite)
bash scripts/ingestion-paths.sh build # every way in
bash scripts/coverage.sh 80           # coverage, as CI measures it (Linux, lcov)
```

The dependencies each platform needs are in the jobs of [`.github/workflows/docker-build.yml`](../.github/workflows/docker-build.yml): `build-and-test` for Linux, `windows-build` (vcpkg) for Windows, `macos-build` (Homebrew) for macOS. hms-cpap uses C++20.

**MariaDB and PostgreSQL.** Database tests run on SQLite always and skip the other two engines unless their servers are given. With `-DBUILD_WITH_MYSQL=ON`:

```bash
export MYSQL_TEST_HOST=127.0.0.1 MYSQL_TEST_PORT=3306 MYSQL_TEST_USER=... MYSQL_TEST_PASSWORD=... MYSQL_TEST_DB=...
export PGHOST=127.0.0.1 PGPORT=5432 PGUSER=... PGPASSWORD=... PGDATABASE=...
export DB_HOST=$PGHOST DB_PORT=$PGPORT DB_USER=$PGUSER DB_PASSWORD=$PGPASSWORD DB_NAME=$PGDATABASE
```

Use throwaway databases: some tests empty whole tables.

**Recorded machine data.** A few parser tests need recorded data the repository does not carry and skip without it. To run them, point `HMS_CPAP_TEST_DATA` at a folder holding `edf/`, `asv/` and `lowenstein_samples/extracted_therapy/` (see `tests/TestData.h`).

## Writing the change

- Follow the style of the code around it.
- A bug fix comes with a test that fails without the fix.
- A user-facing change updates `CHANGELOG.md` under the next version, and the web UI's text in all five languages (`frontend/src/app/i18n/`; the build checks they match).
- A change to the web UI includes screenshots in the pull request.

## Issues

- **Bugs:** [open an issue](https://github.com/hms-homelab/hms-cpap/issues) with what you did, what you expected, what happened, your platform and hms-cpap version, and the log lines around it. Remove anything private from the log first.
- **Ideas:** open an issue describing what you want to do and why.
- **Security problems:** open an issue that says only that you found one, with no details. A maintainer will contact you.

## License

By contributing you agree that your contribution is licensed under the [MIT License](../LICENSE). The Sleep Bridge component is a prebuilt library under its own licence ([LICENSE-sleepbridge](../LICENSE-sleepbridge)); its source is not in this repository.
