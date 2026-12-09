#!/usr/bin/env python3

"""Find successful jobs of earlier runs that tested the same tree.

"reuse-ci.py predict" tells a contributor which jobs of a PR run would
reuse them; see "Using fork CI before opening a PR" in ../README.md.
"""

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request


WORKFLOWS = {
    "zfs-qemu": ("zfs-qemu.yml", "ubuntu-24.04", None, {
        "Setup QEMU", "Start build machine", "Install dependencies",
        "Build modules", "Setup testing machines", "Run tests", "Test Summary",
    }),
    "zloop": ("zloop.yml", "ubuntu-24.04", "zloop", {
        "Install dependencies", "Autogen.sh", "Configure", "Make",
        "Install", "Tests",
    }),
    "unit-tests": ("unit-tests.yml", "ubuntu-24.04", "unit-tests", {
        "Install dependencies", "Autogen", "Configure", "Unit tests",
    }),
    "zfs-arm": ("zfs-arm.yml", "ubuntu-24.04-arm", "ZFS ARM build", {
        "Install dependencies", "Build modules",
    }),
    "checkstyle": ("checkstyle.yaml", "ubuntu-22.04", "checkstyle", {
        "Install dependencies", "Prepare", "Configure", "Make",
        "Checkstyle", "Lint", "CheckABI",
    }),
}
# make checkstyle also checks the message of the head commit (commitcheck).
SAME_MESSAGE = {"checkstyle"}
# The CI type selects the OS list and test suite of a QEMU PR run.  Setup
# records it in the name of a step, which the jobs API returns.
CI_TYPE_STEP = "CI type: "
MAX_AGE = datetime.timedelta(days=7)
# Push runs of one commit to consider, e.g. after pushing it to a PR branch,
# and PR runs of one branch.
MAX_RUNS = 10
# Latest push runs in which to look for other commits of the same tree.
RECENT_RUNS = 100
# Waiting for unfinished fork jobs: the longest wait allowed, how long
# jobs that have not started are waited for, the time between checks
# (seconds), and the API requests to leave to other jobs.
MAX_WAIT = 300 * 60
START_WAIT = 30 * 60
POLL = 10 * 60
MIN_RATE = 200


def github_api(path):
    request = urllib.request.Request(
        f"https://api.github.com/{path}", headers={
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {os.environ['GH_TOKEN']}",
            "X-GitHub-Api-Version": "2022-11-28",
        })
    with urllib.request.urlopen(request, timeout=10) as response:
        remaining = response.headers.get("X-RateLimit-Remaining")
        if remaining is not None and int(remaining) < MIN_RATE:
            raise RuntimeError(f"only {remaining} API requests left")
        return json.load(response)


def run_mismatch(run, repo, event, head, filename, now):
    """Why a run cannot supply results for the head, or None if it can."""
    created = datetime.datetime.fromisoformat(
        run["created_at"].replace("Z", "+00:00"))
    if run["head_commit"] is None:
        return "no head commit"
    if run["head_commit"]["tree_id"] != head["tree"]:
        return "different tree"
    if (head["message"] is not None and
            head["message"] != run["head_commit"]["message"]):
        return "different commit message"
    if run["event"] != event:
        return f"{run['event']} run"
    if run["path"] != f".github/workflows/{filename}":
        return "different workflow"
    if (run["repository"]["full_name"].lower() != repo.lower() or
            run["head_repository"]["full_name"].lower() !=
            head["repo"].lower()):
        return "different repository"
    if now < created:
        return "newer than the time of the check"
    if now - created > MAX_AGE:
        return f"{(now - created).days} days old"
    return None


def usable_run(run, repo, event, head, filename, now):
    return run_mismatch(run, repo, event, head, filename, now) is None


def successful_job(job, run, runner, required_steps):
    if (job["head_sha"] != run["head_sha"] or job["run_id"] != run["id"] or
            job["status"] != "completed" or
            job["conclusion"] != "success" or
            job["labels"] != [runner]):
        return False
    steps = {step["name"]: step for step in job["steps"]}
    return all(name in steps and
               steps[name]["status"] == "completed" and
               steps[name]["conclusion"] == "success"
               for name in required_steps)


def tested_nothing(job, required_steps):
    """Whether a job skipped all its work, as one reusing a job does."""
    steps = {step["name"]: step["conclusion"] for step in job["steps"]}
    return all(steps.get(name) == "skipped" for name in required_steps)


def find_jobs(api, queries, head, workflow, names, now, ci_type,
              this_run):
    """Return reusable jobs, and the targets of running and queued jobs."""
    filename, runner, job_name, required_steps = WORKFLOWS[workflow]
    # QEMU push runs use full tests, even with ZTS_OS_OVERRIDE. Dispatch
    # runs can use different inputs.
    now = now or datetime.datetime.now(datetime.timezone.utc)
    runs = {}
    for repo, event, params in queries:
        query = urllib.parse.urlencode({"event": event, **params})
        for run in api(f"repos/{repo}/actions/workflows/{filename}/runs"
                       f"?{query}")["workflow_runs"]:
            if (run["id"] != this_run and
                    usable_run(run, repo, event, head, filename, now)):
                runs[run["id"]] = run
    result = {}
    decided = set()
    running = set()
    queued = set()
    # Runs are newest first.  The newest finished result for each job
    # decides it: a success is reused, a failure is not, and an older
    # success never replaces it.  A job that was cancelled, skipped or has
    # not finished yet (for example in the run started by pushing an
    # already tested commit to the PR branch) has no result, so an older
    # run of the same tree can still supply one.  So has a job that only
    # reused another: the search goes on to the job it reused.
    for run in sorted(runs.values(), reverse=True,
                      key=lambda run: (run["created_at"], run["id"])):
        if len(decided) == len(names):
            break
        jobs = api(f"repos/{run['repository']['full_name']}/actions/runs/"
                   f"{run['id']}/jobs?filter=latest&per_page=100")
        # A truncated matrix cannot establish which results are current.
        if jobs["total_count"] > len(jobs["jobs"]):
            break
        # A PR run of QEMU jobs counts only with the same CI type.  The new
        # run of a PR branch cancels its earlier runs, so jobs of those that
        # have not finished are not waited for.
        pr_run = run["event"] == "pull_request"
        if pr_run and job_name is None and not any(
                step["name"] == f"{CI_TYPE_STEP}{ci_type}"
                for job in jobs["jobs"] for step in job["steps"]):
            continue
        matrix = [(names[job["name"]], job) for job in jobs["jobs"]
                  if job["name"] in names and
                  (job["status"] == "completed" or not pr_run)]
        # A run lists its QEMU jobs only once its Setup job is done.
        if not matrix and run["status"] != "completed" and not pr_run:
            queued.update(names.values())
        for target, job in matrix:
            if target in decided:
                continue
            if job["status"] == "in_progress":
                running.add(target)
            elif job["status"] != "completed":
                queued.add(target)
            elif (job["conclusion"] not in ("cancelled", "skipped") and
                  not tested_nothing(job, required_steps)):
                decided.add(target)
                if successful_job(job, run, runner, required_steps):
                    result[target] = f"{run['html_url']}/job/{job['id']}"
    return result, running - decided, queued - decided


def push_queries(head):
    """Push runs of the head commit, and the latest push runs."""
    return [(head["repo"], "push", {"head_sha": head["sha"],
                                    "per_page": MAX_RUNS}),
            (head["repo"], "push", {"per_page": RECENT_RUNS})]


def search(event_name, event, targets, api, workflow):
    """Return the run queries, the head and the job names to search."""
    job_name = WORKFLOWS[workflow][2]
    # A PR run looks at the earlier runs of its branch and at the push runs
    # of its fork, a push run at the push runs of its repository.
    if event_name == "pull_request":
        pr = event["pull_request"]
        repo = pr["base"]["repo"]["full_name"]
        head = {"repo": pr["head"]["repo"]["full_name"],
                "sha": pr["head"]["sha"]}
        queries = [(repo, "pull_request",
                    {"branch": pr["head"]["ref"], "per_page": MAX_RUNS})]
        if head["repo"].lower() != repo.lower():
            queries += push_queries(head)
    else:
        head = {"repo": event["repository"]["full_name"],
                "sha": event["after"]}
        queries = push_queries(head)

    # A run tests the tree of its commit, so its results also apply to a
    # commit that differs only in its message or history.
    commit = api(f"repos/{head['repo']}/git/commits/{head['sha']}")
    head["tree"] = commit["tree"]["sha"]
    head["message"] = (commit["message"] if workflow in SAME_MESSAGE
                       else None)
    names = ({f"qemu-x86 ({target})": target for target in targets}
             if job_name is None else {job_name: workflow})
    return queries, head, names


def reusable_jobs(event_name, event, targets, api=github_api, now=None,
                  workflow="zfs-qemu", wait=0, clock=time.monotonic,
                  sleep=time.sleep, ci_type=None, this_run=None):
    job_name = WORKFLOWS[workflow][2]
    if job_name is None and not targets:
        return {}
    queries, head, names = search(event_name, event, targets, api, workflow)
    # Wait for jobs that have no result yet, then reuse those that
    # succeeded.  A fork out of runners may not start its jobs for hours,
    # so jobs that have not started soon are not waited for.
    start = clock()
    late = set()
    while True:
        result, running, queued = find_jobs(api, queries, head, workflow,
                                            names, now, ci_type, this_run)
        waited = clock() - start
        if waited >= START_WAIT:
            late |= queued
        pending = " ".join(sorted((running | queued) - late))
        if not pending or waited >= wait:
            if pending and wait > 0:
                print(f"Stopped waiting for fork jobs: {pending}",
                      file=sys.stderr)
            return result
        print(f"Waiting for fork jobs: {pending}", file=sys.stderr)
        sleep(min(POLL, wait - waited))


def cached(api, at=None):
    """Answer each request once, so that a prediction sees one state.
    With a time, show jobs as they were then."""
    answers = {}

    def call(path):
        if path not in answers:
            # Unlike CI, which then runs every job, try a slow request again.
            for attempt in range(3):
                try:
                    answers[path] = api(path)
                    break
                except (TimeoutError, urllib.error.URLError) as error:
                    if (attempt == 2 or
                            isinstance(error, urllib.error.HTTPError)):
                        raise
            for job in answers[path].get("jobs", []) if at else []:
                if (job["started_at"] or "9") > at:
                    job.update(status="queued", conclusion=None)
                elif (job["completed_at"] or "9") > at:
                    job.update(status="in_progress", conclusion=None)
        return answers[path]
    return call


def runs_of(api, repo, filename, event, params):
    query = urllib.parse.urlencode({"event": event, **params})
    return api(f"repos/{repo}/actions/workflows/{filename}/runs?{query}"
               )["workflow_runs"]


def explain(api, queries, head, workflow, names, target, now, ci_type,
            others):
    """Why find_jobs() found no result to reuse for a target."""
    filename, runner, job_name, required_steps = WORKFLOWS[workflow]
    usable = {}
    rejected = list(others)
    for repo, event, params in queries:
        for run in runs_of(api, repo, filename, event, params):
            why = run_mismatch(run, repo, event, head, filename, now)
            if why is None:
                usable[run["id"]] = run
            else:
                rejected.append((run, why))
    # The runs find_jobs() searched, newest first.
    notes = []
    for run in sorted(usable.values(), reverse=True,
                      key=lambda run: (run["created_at"], run["id"])):
        jobs = api(f"repos/{run['repository']['full_name']}/actions/runs/"
                   f"{run['id']}/jobs?filter=latest&per_page=100")["jobs"]
        if (run["event"] == "pull_request" and job_name is None and
                not any(step["name"] == f"{CI_TYPE_STEP}{ci_type}"
                        for job in jobs for step in job["steps"])):
            notes.append(f"PR run of another CI type {run['html_url']}")
            continue
        found = [job for job in jobs if names.get(job["name"]) == target]
        if not found:
            notes.append(f"{run['status']}, no {target} job yet "
                         f"{run['html_url']}"
                         if run["status"] != "completed" else
                         f"no {target} job in {run['html_url']}")
        for job in found:
            url = f"{run['html_url']}/job/{job['id']}"
            if job["status"] != "completed":
                notes.append(f"{job['status']} {url}")
            elif job["conclusion"] in ("cancelled", "skipped"):
                notes.append(f"{job['conclusion']} {url}")
            elif not tested_nothing(job, required_steps):
                why = job["conclusion"]
                if successful_job(job, run, runner, required_steps):
                    why = "other steps or runner"
                return "; ".join([f"{why} {url}", *notes])
    if notes:
        return "; ".join(notes)
    # No run of the tree qualified: say why the latest ones did not.
    rejected.sort(reverse=True, key=lambda item: item[0]["created_at"])
    for run, why in rejected:
        if why != "different tree":
            return f"{why} {run['html_url']}"
    for run, why in rejected:
        if run["head_branch"] == head["branch"]:
            return (f"different tree: {run['head_branch']} ran at "
                    f"{run['head_sha'][:12]} {run['html_url']}")
    return f"no push run of this tree in {head['repo']}"


def git(*args):
    return subprocess.run(["git", *args], check=True, text=True,
                          capture_output=True).stdout.strip()


def fetch_missing(repo, sha):
    """Fetch a missing commit; only FETCH_HEAD changes."""
    try:
        git("cat-file", "-e", f"{sha}^{{commit}}")
    except subprocess.CalledProcessError:
        print(f"Fetching {sha} from {repo}", file=sys.stderr)
        git("fetch", "--quiet", "--no-tags",
            f"https://github.com/{repo}.git", sha)


def predict(argv):
    """Print which jobs a PR run of a fork commit would reuse, and why
    the others would run."""
    parser = argparse.ArgumentParser(
        prog="reuse-ci.py predict",
        description="Predict which jobs of a PR run would reuse earlier "
        "results.  Run it in a clone of the repository, with a GitHub "
        "token in GH_TOKEN or GITHUB_TOKEN, or gh logged in.")
    parser.add_argument("branch", nargs="?",
                        help="fork branch whose head is or would become "
                        "the PR head (default: the PR's branch)")
    parser.add_argument("--pr", type=int,
                        help="existing PR that the commit would update")
    parser.add_argument("--fork", help="fork repository (default: the "
                        "PR's, else the GitHub repository of remote origin)")
    parser.add_argument("--repo", default="openzfs/zfs",
                        help="base repository (default: %(default)s)")
    parser.add_argument("--base", help="base branch or commit (default: "
                        "the PR's base branch, else master)")
    parser.add_argument("--sha", help="commit to check instead of the "
                        "branch head")
    parser.add_argument("--at", help="check as of this ISO 8601 time "
                        "instead of now, to compare with an earlier PR run")
    args = parser.parse_args(argv)

    if not os.environ.get("GH_TOKEN"):
        token = os.environ.get("GITHUB_TOKEN")
        try:
            token = token or subprocess.run(
                ["gh", "auth", "token"], text=True,
                capture_output=True).stdout.strip()
        except OSError:
            pass
        if not token:
            parser.error("no GitHub token: set GH_TOKEN or log in with gh")
        os.environ["GH_TOKEN"] = token
    now = datetime.datetime.now(datetime.timezone.utc)
    if args.at:
        now = datetime.datetime.fromisoformat(args.at.replace("Z", "+00:00"))
        if now.tzinfo is None:
            now = now.replace(tzinfo=datetime.timezone.utc)
    api = cached(github_api, args.at and
                 now.astimezone(datetime.timezone.utc).strftime(
                     "%Y-%m-%dT%H:%M:%SZ"))

    pull = api(f"repos/{args.repo}/pulls/{args.pr}") if args.pr else None
    fork = args.fork
    if pull:
        if (fork or pull["head"]["repo"]["full_name"]).lower() != \
                pull["head"]["repo"]["full_name"].lower():
            parser.error(f"#{args.pr} is not from {fork}")
        fork = pull["head"]["repo"]["full_name"]
    if not fork:
        match = re.search(r"github\.com[:/]([^/]+/[^/]+?)(\.git)?/?$",
                          git("remote", "get-url", "origin"))
        if not match:
            parser.error("remote origin is not on GitHub: use --fork")
        fork = match.group(1)
    branch = args.branch or (pull["head"]["ref"] if pull else None)
    if not branch:
        parser.error("name the fork branch, or a PR with --pr")
    ref = pull["head"]["ref"] if pull else branch
    sha = args.sha or api(f"repos/{fork}/branches/"
                          f"{urllib.parse.quote(branch)}")["commit"]["sha"]
    base = args.base or (pull["base"]["ref"] if pull else "master")
    if re.fullmatch(r"[0-9a-f]{7,39}", base):
        base = git("rev-parse", "--verify", f"{base}^{{commit}}")
    elif not re.fullmatch(r"[0-9a-f]{40}", base):
        base = api(f"repos/{args.repo}/branches/"
                   f"{urllib.parse.quote(base)}")["commit"]["sha"]
    fetch_missing(fork, sha)
    sha = git("rev-parse", f"{sha}^{{commit}}")
    fetch_missing(args.repo, base)

    # Pick the CI type and OS list as the Setup job of zfs-qemu.yml does,
    # with the base branch's version of both.
    lists = {ci_type: json.loads(selection) for ci_type, selection in
             re.findall(r"^\s*([a-z*]+)\)\n(?:\s*#.*\n)*"
                        r"\s*os_selection='(\[[^']*\])'",
                        git("show", f"{base}:.github/workflows/zfs-qemu.yml"),
                        re.M)}
    typed = subprocess.run(
        [sys.executable, "-", sha, base], check=True, text=True,
        capture_output=True, input=git(
            "show", f"{base}:.github/workflows/scripts/generate-ci-type.py"))
    ci_type = typed.stdout.split()[0]
    targets = lists.get(ci_type, lists.get("*"))
    if targets is None:
        raise ValueError("cannot find the OS lists in zfs-qemu.yml")

    print(f"{fork} {branch} at {sha[:12]}, base {args.repo} {base[:12]}")
    if pull:
        print(f"#{args.pr} has head {pull['head']['sha'][:12]}" +
              ("" if pull["head"]["sha"] == sha else
               f"; pushing to {ref} starts fork push runs, and their jobs "
               "without results yet do not hide those below"))
    print(typed.stderr.strip().split(": ", 1)[-1])
    try:
        override = api(f"repos/{fork}/actions/variables/ZTS_OS_OVERRIDE")
        print(f"{fork} sets ZTS_OS_OVERRIDE: {override['value']}")
    except urllib.error.HTTPError:
        pass

    event = {"pull_request": {
        "head": {"repo": {"full_name": fork}, "sha": sha, "ref": ref},
        "base": {"repo": {"full_name": args.repo}}}}
    run_upstream = []
    waiting = False
    for workflow, (filename, _, job_name, _) in WORKFLOWS.items():
        if job_name is None and not targets:
            print(f"{workflow}: no jobs for CI type {ci_type}")
            continue
        queries, head, names = search("pull_request", event, targets, api,
                                      workflow)
        head["branch"] = branch
        result, running, queued = find_jobs(api, queries, head, workflow,
                                            names, now, ci_type, None)
        # Also explain with the latest push runs of the branch, and with
        # dispatch runs, which are not searched.
        others = [(run, run_mismatch(run, fork, "push", head, filename, now))
                  for event_name, key, value in (
                      ("push", "branch", branch),
                      ("workflow_dispatch", "head_sha", sha))
                  for run in runs_of(api, fork, filename, event_name,
                                     {key: value, "per_page": MAX_RUNS})]
        created = {run["html_url"]: run["created_at"]
                   for repo, event_name, params in queries
                   for run in runs_of(api, repo, filename, event_name,
                                      params)}
        lines = []
        for target in names.values():
            if target in result:
                until = datetime.datetime.fromisoformat(
                    created[result[target].rsplit("/job/", 1)[0]]
                    .replace("Z", "+00:00")) + MAX_AGE
                lines.append(("reuse", target, f"{result[target]} (until "
                              f"{until:%Y-%m-%d %H:%M} UTC)"))
                continue
            why = explain(api, queries, head, workflow, names, target, now,
                          ci_type, others)
            # Only the QEMU jobs of a PR run wait for unfinished fork jobs.
            if job_name is None and target in running | queued:
                lines.append(("wait", target, why))
                waiting = True
            else:
                lines.append(("run", target, why))
                run_upstream.append(target)
        if job_name is None:
            print(f"{workflow}: {len(result)} of {len(names)} jobs reused")
            if len(lines) > 1 and len({(s, w) for s, _, w in lines}) == 1:
                lines = [(lines[0][0], "all", lines[0][2])]
            for status, target, why in lines:
                print(f"  {status:5} {target:13} {why}")
        else:
            print(f"{workflow}: {lines[0][0]} {lines[0][2]}")

    reusing = {f".github/workflows/{spec[0]}" for spec in WORKFLOWS.values()}
    always = [path.split("/")[-1] for path in git(
        "ls-tree", "--name-only", base, ".github/workflows/").split()
        if path.endswith((".yml", ".yaml")) and path not in reusing and
        re.search(r"^\s+pull_request:", git("show", f"{base}:{path}"), re.M)]
    print(f"Always run: {' '.join(always)}")
    if waiting:
        print("wait: the PR run waits for these fork jobs, up to "
              f"REUSE_WAIT_MINUTES ({START_WAIT // 60} minutes for jobs "
              "not started), and reuses those that succeed")
    if run_upstream:
        print(f"Would run upstream: {' '.join(run_upstream)}")
    return 1 if run_upstream else 0


def main():
    result = {}
    event_name = os.environ.get("GITHUB_EVENT_NAME")
    try:
        if (event_name in ("pull_request", "push") and
                os.environ.get("GITHUB_RUN_ATTEMPT", "1") == "1"):
            with open(os.environ["GITHUB_EVENT_PATH"]) as stream:
                event = json.load(stream)
            # Only a PR run waits, for the push runs of its fork: two push
            # runs of one tree would wait for each other.
            wait = 0
            if event_name == "pull_request":
                wait = 60 * int(os.environ.get("REUSE_WAIT_MINUTES") or 0)
            result = reusable_jobs(
                event_name, event,
                json.loads(os.environ.get("ZTS_TARGETS", "[]")),
                workflow=sys.argv[1] if len(sys.argv) > 1 else "zfs-qemu",
                wait=min(wait, MAX_WAIT), ci_type=os.environ.get("CI_TYPE"),
                this_run=int(os.environ["GITHUB_RUN_ID"]))
    # Whatever goes wrong, reuse nothing and run every job.
    except Exception as error:
        print(f"Cannot reuse CI jobs: {error}", file=sys.stderr)
    print(json.dumps(result))


if __name__ == "__main__":
    if sys.argv[1:2] == ["predict"]:
        try:
            sys.exit(predict(sys.argv[2:]))
        except (OSError, RuntimeError, ValueError, KeyError,
                subprocess.CalledProcessError) as error:
            print(f"Cannot predict: {error} {getattr(error, 'stderr', '')}",
                  file=sys.stderr)
            sys.exit(2)
    main()
