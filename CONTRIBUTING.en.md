<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Contributing

[中文](CONTRIBUTING.md)

## Goal and references

This project makes this tablet look like a Mac to macOS while using the hardware's own capabilities in full. Every piece of work aligns with two references:

- **macOS behaviour reference**: a real Mac running the same macOS version — the path stock components take, the inputs they read, and the responses they expect.
- **Hardware behaviour reference**: the hardware's own ratings and specifications, with this tablet's Linux drivers and vendor source as readable documentation. Vendor policies and Android software restrictions are not references; keep only limits required by hardware ratings, regulations or preventing irreversible damage.

Every change removes one gap between our system and one of those references. We would rather ship a release later than merge a workaround or an unexplained patch: ten lines at the origin beat five hundred that paper over symptoms. The four questions below govern the result and its evidence, not your tools or method.

## Four questions

Answer these four questions in order before writing code and again in your pull request:

1. **What is the gap, and is it worth closing?** What do users actually lose, and what is the evidence (logs, register readings, measurements or a concrete source defect)? If no user loss can be named, do not make the change. A change should deliver a result users can actually use; when a prerequisite is missing, the prerequisite itself is the work. If you cannot prove the root cause, an issue with evidence helps more than a pull request.
2. **Where does the gap begin?** Follow the symptom backwards, asking "why", to the first point where our system diverges from the reference — a hardware fact, a specification clause, a wrong line of code or a bad input read by a stock component. Put the change in the module that owns that concern, and fix or list other symptoms from the same cause. Translating, emulating, compensating or working around where the symptom appears (for instance, working around a missing service elsewhere instead of publishing the minimal IOService class a stock component waits for) usually means the origin has not been found. Follow this tablet's Linux driver and device tree for hardware behaviour, citing file and commit (in the file header for drivers written after one) and stating hardware reasons for any departure; C follows the Linux kernel coding style, other languages the file they are in, and comments say why. Module locations and references live in [Architecture](docs/ARCHITECTURE.en.md#repository-layout-and-where-changes-go).
3. **What is the least mechanism needed?** Reuse first: stock OS mechanisms, then mature tools and existing repository code, writing new code last. Define each fact (board parameter, constant, table, policy) and each implementation once; never copy parameters from another board or project, and never special-case one device in shared code. Delete any line without which the fix still holds. Add no switch, mode, fallback or margin absent from the reference, and no delay, retry, poll or timeout without a cited hardware or protocol source (every limit and threshold cites its source). Handle only failures that actually occur: fail cleanly with a clear error so failure or absent hardware leaves the user no worse off than before. Do not add compatibility code for older versions unless installed users cannot be fixed without it.
4. **How do we know it works?** Match the evidence to how the problem arises and what you claim: a deterministic bug found by reading code needs unit tests and review; an intermittent or timing issue needs a reproducer and repeated counts; a performance change gives three numbers measured under the same tool and conditions — before, after and reference (this same tablet running Ubuntu). Avoid ceremonial tests. Verify in the project's real build and CI environment, keep every claim aligned with the final diff, and state build, scenario, result and what was not tested; never report a test that did not run.

## Workflow

- **One gap per pull request** (one topic), based on the latest `main`.
- **Direct pull request vs. design issue**: if all four questions are clear before coding and the change is normal-sized (at most about 300 changed non-test lines and at most 2 modules), go ahead and implement it (you can put your four answers in a plan file and run `tools/pr-check --plan <file>` for a fresh-session check first). If any question is uncertain, the change exceeds that scope, or it relaxes a security or containment boundary, open a [design issue](.github/ISSUE_TEMPLATE/design.yml) with your four answers and wait for maintainer feedback before writing code.
- **Responding to review**: default to evidence or deletion. Before introducing a new recovery, retry, timeout or fallback mechanism, explain how the failure it guards against actually happens in the real system.

## Hard rules

These rules have no exceptions:

1. **No bypassing checks.** Never disable or relax a check, test, assertion, compiler warning or security policy to pass, and never change a hash without changing the input it protects.
2. **No dead code or patch-on-patch history.** Leave no commented-out code, `#if 0`, switches reserved "for later" or leftover debug logs. History must read as if you got it right the first time: no later commit rewriting lines an earlier one added, no "address review" commits, and no out-of-topic reformatting, renaming or refactoring.
3. **Commit and licence form.** Each commit is one logical change that builds on its own, with an English message (`area: summary`, at most 80 characters, body saying why). Commit under your own identity; AI-authored work carries a `Co-Authored-By:` trailer naming the model and names the tools and models in the pull request. Never add `Signed-off-by:`, `Tested-by:` or `Reviewed-by:` for anyone. Every file carries an SPDX identifier, in the file or in a sibling `.license` file.

### Sources, data and storage

1. **Hardware parameters have a source**: stock firmware, a named commit of a Linux driver, or a datasheet. They must hold for every memory size of the board.
2. **Imported code** keeps its authors, dates, messages and licence, adds an `Origin:` line with the source repository and commit, and is recorded in `NOTICE` and `pins/`. Local changes go in separate commits.
3. **Stock firmware** shared by the model may go under `firmware/vendor/`, with the stock image, member path, SHA-256 and licence information.
4. **Never in commits, issues, pull requests or attachments**: Apple restore image members, kernel collections, system volumes and boot images containing them; serial numbers, wireless addresses, per-device calibration and identifiers; credentials, private keys, personal paths and session logs. Scripts that obtain such inputs locally are welcome.
5. **Storage safety.** Code that can write internal storage accepts only the macOS partitions: Apple APFS type GUID and the name `macos_root` or `macos_data`. Everything else is refused at run time, and default drivers do not enable writing. Host install tools may lay out the dedicated `macos_esp` after checking its EFI type GUID and name; boot partitions are handled by the explicit coexistence install flow. The standalone host installer, after the user passes `--erase-android` explicitly and host backups are complete, may adjust userdata and the Linux/macOS partitions after it in the GPT according to the known layout, erase userdata/metadata and write boot_a; only when restoring the stock triplet may it write init_boot_a and vendor_boot_a. All other partitions stay read-only.

## Before you submit

1. **The hard checks pass.** Run `tools/pr-check --pr-body <description file>` and fix every FAIL, rewriting commits until none remain; confirm each commit builds with `tools/build`. It runs each commit's affected host tests (`tests/host-tests.toml`) and checks commit messages, `git diff --check`, SPDX, Chinese/English doc pairs, the pull request template, the design-issue requirement on oversized changes, and leftovers such as `#if 0` or removed assertions. CHECK lines go to self-review. CI runs the same checker on every pull request.
2. **Independent self-review.** Open a fresh session without the context in which the code was written (preferably a stronger model or one from another vendor) and give it the whole output of `tools/pr-check --review --pr-body <description file>` (these rules, the [review prompt](.github/review-prompt.md), the description, CHECK lines, commits and diff). On REVISE or REJECT, revise and review again in a fresh session until ACCEPT, or explain objection by objection in the pull request why you did not change it.
3. **Fill out the [pull request template](.github/pull_request_template.md)** covering all four questions, self-review verdict, AI tools and models used, and sources/licensing.

Testing on a device is yours to do. Nothing in this repository's documentation authorises a tool or agent to flash, wipe or reboot a device.

## How the maintainer handles pull requests

- A pull request that fails hard checks, leaves the description empty, misses the four questions or makes an oversized change without prior design agreement is closed with reasons rather than reviewed line by line; when unsure, open a [design issue](.github/ISSUE_TEMPLATE/design.yml) first. You are welcome to reopen once fixed.
- When the evidence is valuable but the fix is at the wrong layer, the maintainer rewrites it at the root cause, credits you with `Reported-by:` or `Suggested-by:`, and says so in the pull request.
- An issue with only evidence (logs, register readings, steps to reproduce) is a good contribution too.
