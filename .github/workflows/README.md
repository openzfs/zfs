
## CI overview

The main test pipeline is `zfs-qemu.yml`. Code checking and other
workflows run independently alongside it.

```mermaid
flowchart TB
subgraph Functional testing
  Setup[test-config: pick ci_type + OS matrix]
  Setup --> almalinux
  Setup --> centos[centos-stream]
  Setup --> debian
  Setup --> fedora
  Setup --> ubuntu
  Setup --> freebsd
  almalinux --> Cleanup[cleanup + summary]
  centos --> Cleanup
  debian --> Cleanup
  fedora --> Cleanup
  ubuntu --> Cleanup
  freebsd --> Cleanup
end

subgraph Code checking
  checkstyle.yaml
  codeql.yml
  smatch.yml
end

subgraph Other workflows
  zfs-arm.yml
  zloop.yml
  labels.yml
  zfs-precheck.yml
end
```

Every `qemu-vm` matrix entry runs on a fixed `ubuntu-24.04` host.
The steps inside one entry are:

1) set up QEMU and boot the guest (~2-4m)
2) install build dependencies in the guest (~2-4m)
3) build zfs modules in the guest (~8-12m)
4) run functional tests (~2-4h)
5) package and upload per-OS test logs (~10s)

A per-OS entry takes about 3 to 4 hours. Once all entries finish, the
`cleanup` job aggregates the results into a summary.

### `ci_type` selection

`test-config` runs `.github/workflows/scripts/generate-ci-type.py` against
the PR's changed files and picks one of:

| `ci_type` | OS matrix                                  |
|-----------|--------------------------------------------|
| `docs`    | empty (documentation-only PRs)             |
| `quick`   | 6 Linux + 1 FreeBSD                        |
| `linux`   | all supported Linux distros                |
| `freebsd` | all supported FreeBSD versions             |
| default   | cross-platform sample                      |

Pushes to `openzfs/zfs` skip the matrix entirely; only PRs (and pushes to
forks) build.

Authors can force a specific ci_type by adding `ZFS-CI-Type: <type>` to
the most recent commit message. The `ZTS_OS_OVERRIDE` repository variable
can also alter the selection. The `workflow_dispatch` trigger accepts
`fedora_kernel_ver` (Fedora-only run with a chosen kernel) and
`specific_os` (pin the matrix to one OS).

### Reusing earlier QEMU results

PRs can reuse QEMU results of earlier runs of the same PR and of their
source fork without a repository allowlist or additional configuration.

For each requested OS, `test-config` looks for a successful job in the
runs that tested the same tree as the PR head, newest first: the latest
ten PR runs of the PR branch in the base repository, and the push runs
of the source fork, that is the latest ten runs of the exact PR head SHA
and the runs of other commits with that tree among the latest hundred
push runs. A commit that differs only in its message or history, such as
one amended to add a sign-off or reworded after a review, reuses the
results of the commit it replaces. A run must be no more than seven days
old. Build, test and summary steps must all have completed successfully
on `ubuntu-24.04`.

The CI type of a PR run selects its OS list and test suite, and depends
on the commit messages and on the files that differ from the base, so a
reworded or rebased commit can change it. `test-config` records it in
the name of one of its steps (`CI type: quick`), and a PR run is reused
only by a run of the same CI type. Runs that recorded none, from before
this rule, are not reused.
Push runs use full tests, so they also cover PRs requesting quick tests.
`ZTS_OS_OVERRIDE` in a fork can reduce the available OS results; missing
OS jobs still run in the base repository. Dispatch runs are not reused
because they can select different inputs.

Push runs reuse the push runs of their own repository in the same way, so
pushing a reworded commit to a fork runs only the jobs that have no
successful result for its tree yet. A job that only reused another job
has no result of its own, and the search goes on to the job it reused.

Reused matrix jobs report success with a link to the original job and
logs. The cleanup summary links to these results; their artifacts remain
in the fork. Failed or unfinished jobs and unavailable API responses fall
back to normal testing. The newest finished result for each job
decides it, using each job's latest attempt, so an older success cannot
replace a newer failure. Jobs that were cancelled, skipped or are still
running have no result, so pushing an already tested commit to a PR branch
(which starts another push run for it) or cancelling a run does not hide
an older successful job of the same tree. The other reused workflows
below search the same way.

When a PR is pushed, its fork usually starts a push run of the same
commit at the same time. If that run, or another push run of the same
tree, has QEMU jobs without a result yet, `test-config` waits for them,
checking every ten minutes, then reuses those that succeeded and runs the
others in the base repository as usual. Only the Setup job waits, so
the wait holds one runner rather than one per OS. It lasts at most
`REUSE_WAIT_MINUTES` minutes, a repository variable (default 240, at most
300, 0 disables waiting): QEMU jobs take two to four hours. Jobs that
have not started after 30 minutes, for example because the fork has no
runner free, are not waited for. Successful jobs of a run still in
progress are reused, as their result is final. Any API error ends the
search without reuse, as does running short of API requests (fewer than
200 left). The other workflows below run in a single job, which would
hold a runner as long by waiting as by testing, so they do not wait.
Unfinished jobs of earlier PR runs are not waited for, since a new PR run
cancels the earlier runs of its branch, and push runs do not wait.

Earlier results are reused only on the first workflow attempt. Requested
reruns execute the selected jobs in the base repository, including
selective QEMU matrix reruns that retain the original Setup outputs.

This version checks run and step metadata and assumes the fork uses the
standard full-testing push workflow. It does not compare workflow or
script contents with the PR base, allowing its own PR to demonstrate
reuse. Comparing CI files is deferred to a later change.

### Reusing zloop results

The `zloop` job uses the same helper, `reuse-ci.py zloop`, to find a
successful job for the PR head tree. Push and PR jobs use
the same build configuration (debug, ASAN and UBSAN) and test command.
Dependency installation, autogen, configure, make, install and tests
must all have succeeded on `ubuntu-24.04`. The same run age and source
repository checks apply as for QEMU.

A matching result skips build and testing in the PR job and links to
the original job logs. Otherwise the usual zloop steps run. Successful
zloop jobs do not upload artifacts, so reuse needs no artifact transfer.

### Reusing other results

`unit-tests`, `zfs-arm` and `checkstyle` also use `reuse-ci.py`, passing
their workflow name. The helper specifies each workflow's file, runner,
job name and required successful steps. All use the same tree, run age,
source repository and first-attempt checks as QEMU and zloop.

Unit tests require the complete userspace build and test sequence on
`ubuntu-24.04`. ARM requires dependency installation and the build/sanity
test step on `ubuntu-24.04-arm`; manual runs with a custom GCC are not
reused. Checkstyle requires prepare, configure, build, style, lint and
ABI checks on `ubuntu-22.04`. Checkstyle also checks the message of the
head commit (`make commitcheck`), so it reuses only a job of a commit
with the same tree and message. Missing or failed results run normally,
as do manually requested reruns.

### Using fork CI before opening a PR

Fork results save the base repository hours of QEMU runners for each PR
and each push to one, but only if they match.  Before opening or
updating a PR:

1) Push the final branch to your fork.  Its push runs test the default
   OS list with full tests.  To update a PR, push to another branch, not
   the PR branch: a push to the PR branch starts the PR run at once, and
   of its workflows only QEMU waits for fork results.
2) Wait until every workflow is green for that exact head.  The PR
   run's wait for unfinished fork jobs is a fallback, not a reason to
   open early: zloop, unit-tests, zfs-arm and checkstyle do not wait
   and run upstream.  To retry a failed job, rerun only that job
   (`gh run rerun RUN --job JOB`), not the whole run.  To see why a
   QEMU job failed, read the "unexpected" section of `summary.txt` in
   its `Logs-functional-OS` artifact; the job log also lists expected
   failures.
3) Check what the PR run would reuse:

   ```sh
   .github/workflows/scripts/reuse-ci.py predict BRANCH        # new PR
   .github/workflows/scripts/reuse-ci.py predict BRANCH --pr N # update
   ```

   For an update, BRANCH is the branch you tested, not the PR branch.
   It runs the same search as `test-config`, from a clone of the
   repository with the base branch's CI scripts, using `GH_TOKEN`,
   `GITHUB_TOKEN` or `gh`.  For each job it prints the fork job it
   would reuse, the unfinished fork job it would wait for, or why it
   would run.  It exits 0 when nothing would run again.
4) Open the PR from that branch, or push that commit to the PR branch
   (`git push --force-with-lease origin BRANCH:PR-BRANCH`).  A commit
   that only rewords or signs off a tested one can go straight to the
   PR branch, as its tree has results: only checkstyle runs again.

Results are not reused when:

- the tree differs: rebasing or changing the branch needs new fork runs;
  rewording a commit does not, but checkstyle needs the same message;
- the CI type differs: commit messages and changed files select the OS
  list, and a PR whose CI type is `linux` or `freebsd` needs OS that
  push runs do not test (see "Supported guests");
- the fork runs are more than seven days old;
- the fork job failed or was cancelled, or the run was dispatched by
  hand;
- the fork sets `ZTS_OS_OVERRIDE`, which leaves out the other OS;
- the PR workflow is rerun in the base repository: reruns test again.

### Supported guests

Auto-selected by CI type (`full` is the default, and push runs use it):

- `full`: almalinux 8/9/10, alpine 3.24, debian 12/13, fedora 44/45,
  ubuntu 22/24/26; FreeBSD 14.4-RELEASE, 15.1-RELEASE, 15.2-STABLE,
  16.0-CURRENT
- `linux`: almalinux 8/9/10, centos-stream 9/10, debian 11/12/13,
  fedora 44/45, ubuntu 22/24/26
- `freebsd`: 14.4-RELEASE, 14.5-STABLE, 15.1-RELEASE, 15.2-STABLE,
  16.0-CURRENT
- `quick`: almalinux 8/9/10, debian 12, fedora 45, ubuntu 26;
  FreeBSD 15.2-STABLE

Available via `specific_os` or `ZTS_OS_OVERRIDE`:

- archlinux, tumbleweed

### Code checking

- `checkstyle.yaml`: source-style checks
- `codeql.yml`: CodeQL analysis
- `smatch.yml`: smatch analysis

#### Custom CodeQL queries

The C++ CodeQL job runs the custom-query fixtures before autobuild.
CI uses the libraries supplied by the analysis action, so the fixtures
exercise the same libraries as the production analysis.

To run the fixtures locally with the CodeQL CLI:

```sh
codeql pack ci -- .github/codeql/custom-queries/cpp
codeql pack ci -- .github/codeql/custom-queries/cpp-tests
codeql test run -- .github/codeql/custom-queries/cpp-tests
```

The committed locks select dependency versions for package-cache or
registry resolution. Source packs from a workspace or `--additional-packs`
take precedence over locked versions.

Use `codeql test run --learn` to update a test's `.expected` file after an
intentional result change. Review the diff for both missing and unexpected
alerts before committing it.

### Other workflows

- `zfs-arm.yml`: ARM build on `ubuntu-24.04-arm`
- `zloop.yml`: host-side zloop
- `labels.yml`: maintains PR labels:
  - status labels, and every 3 hours `Status: Changes Requested`, which
    replaces `Status: Revision Needed`, on PRs other than drafts whose head
    a reviewer with write access has asked to change
  - review labels, every 3 hours, from the reviews of the code a PR has
    now by others than its author and bots: `Status: Maintainer Reviewed`
    or `Status: Maintainer Approved` for a reviewer who can push to the
    repository, `Status: Contributor Reviewed` or
    `Status: Contributor Approved` for anyone else, Approved when their
    latest verdict approves that code.  A label goes when another one
    outranks it in both, so that only `Status: Maintainer Reviewed` and
    `Status: Contributor Approved` can go together.  A push that changes
    the code of a PR removes all four, and a rebase or a merge of its base
    branch, squashed fixups or a reworded commit do not.
    `Status: Maintainer Approved` replaces `Status: Accepted`: a
    maintainer can still add it by hand to accept a PR, and then only such
    a push removes it
  - `Status: Review Needed`, which replaces `Status: Code Review Needed`,
    goes, on PRs other than drafts, once a PR carries
    `Status: Maintainer Approved` or `Status: Changes Requested`, unless
    someone other than a bot added it last; it comes back when the
    approval goes, from a review or a push, and no revision is needed
  - `Status: Re-review Needed`, on PRs other than drafts that were
    reviewed and have changed since: a push that removes the review labels
    adds it, and so does marking ready for review a PR without review
    labels whose reviews by others than its author and bots are all of
    other commits than its head.  It goes when the PR becomes a draft, and
    every 3 hours once a review of the code the PR has now comes in,
    unless someone other than a bot added it last
  - size labels, from the lines each PR changes
  - `Component: CI`, `Component: Test Suite`, `Type: Documentation` and
    `Type: Building`, for PRs that change only CI, tests, documentation or
    the build and packaging
  - type and priority labels, from the boxes ticked in the PR template,
    for PRs that have none of that kind; `Type: Breaking Change` and
    `Type: Library API Change` are kinds of their own
  - type and component labels, from the issues each PR closes, for PRs
    that have none of that kind
  - `Status: Blocked`, on PRs that declare "Depends on #N" while any of
    those PRs or issues is open; a PR that no longer declares any loses
    it, unless it was added by hand
  - `Status: Merge Conflict`, on PRs that conflict with their base, checked
    when a PR is opened, pushed to or reopened, and every 3 hours
  - `Status: Inactive`, every 3 hours, on PRs, drafts included, with no
    commit, comment, review or change of state by anyone but a bot for 90
    days; it goes once there is some, unless it was added by hand

  Running it by hand applies the jobs that label every open PR, all of
  them or the one chosen.  A first run over many unlabelled PRs is best
  made one job at a time, an hour apart, to stay within GitHub's limits of
  1,000 REST API requests and 500 label changes an hour for the workflow's
  token.
- `zfs-precheck.yml`: quick checks on one VM; for PRs that add a test in
  one commit and fix the bug in a later commit, checks that the test
  fails on the test commit and passes on the PR head (see below)
- `zfs-qemu-packages.yml`: manually dispatched, builds release RPMs or
  tests RPM installation from the ZFS yum repo
- `freebsd-ci-image.yml`: every 6 hours, caches the newest FreeBSD CI
  test image for the `freebsd16-0c` QEMU job, which restores it from the
  cache.  The job downloads a newer image only when the cached one is out
  of date, for at most 20 minutes, and otherwise boots the cached one

### Failing test, then fix (`zfs-precheck.yml`)

A bug fix is easiest to review when the PR first adds a test that shows
the bug, then fixes it.  `zfs-precheck.yml` checks that pattern.  Its
`Detect` job runs `scripts/failfirst-detect.py` over the PR's commits and
looks for a *test commit*:

- it changes only files under `tests/`,
- it adds or modifies at least one test script (other than `setup.ksh`
  and `cleanup.ksh`), or a channel program (`.zcp`) that is run by the
  `.ksh` test of the same name, and
- a later commit in the PR changes files outside `tests/`.

For each test commit (up to four), a `Verify` job builds that commit with
`--enable-debug` in one `ubuntu24` VM and runs the tests it adds or
modifies; at least one of them must fail, be killed, hang or crash the
kernel.  Another `Verify` job builds the PR head and runs the same tests;
all of them must pass without kernel errors.  Tests run one at a time
with `zfs-tests.sh -t`, and the VM is restarted after a crash or hang.
The `Verdict` job collects the results.  PRs without a test commit finish
after `Detect`.

The repository variables `FAILFIRST_OS` and `FAILFIRST_UPSTREAM` change
the test OS and the repository whose `master` is the base for pushes.
