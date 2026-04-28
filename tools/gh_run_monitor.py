#!/usr/bin/env python3
import argparse
import json
import subprocess
import sys
import time


def gh_json(args):
    out = subprocess.check_output(["gh", *args], text=True)
    return json.loads(out)


def pick_run_id(args):
    if args.run_id:
        return args.run_id

    data = gh_json([
        "run", "list",
        "--limit", str(args.limit),
        "--json", "databaseId,workflowName,event,displayTitle,status,headBranch",
    ])

    for run in data:
        if args.workflow and run.get("workflowName") != args.workflow:
            continue
        if args.event and run.get("event") != args.event:
            continue
        return run["databaseId"]

    raise SystemExit("no matching run found")


def summarize(run):
    lines = []
    header = f"run={run['url']} status={run['status']}"
    if run.get("conclusion"):
        header += f" conclusion={run['conclusion']}"
    lines.append(header)

    for job in run.get("jobs", []):
        job_line = f"job={job['name']} status={job['status']}"
        if job.get("conclusion"):
            job_line += f" conclusion={job['conclusion']}"
        lines.append(job_line)
        for step in job.get("steps", []):
            step_line = f"  step={step['number']}:{step['name']} status={step['status']}"
            if step.get("conclusion"):
                step_line += f" conclusion={step['conclusion']}"
            lines.append(step_line)

    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description="Monitor a GitHub Actions run through gh.")
    parser.add_argument("--run-id", type=int, help="Specific GitHub Actions run id to watch")
    parser.add_argument("--workflow", help="Workflow name to select when run id is omitted")
    parser.add_argument("--event", help="Event type to select when run id is omitted")
    parser.add_argument("--limit", type=int, default=10, help="How many recent runs to inspect")
    parser.add_argument("--interval", type=float, default=5.0, help="Polling interval in seconds")
    parser.add_argument("--fail-on-unsuccessful", action="store_true",
                        help="Exit non-zero unless the run concludes with success")
    args = parser.parse_args()

    run_id = pick_run_id(args)
    last_snapshot = None

    while True:
        run = gh_json([
            "run", "view", str(run_id),
            "--json", "status,conclusion,jobs,url",
        ])
        snapshot = summarize(run)
        if snapshot != last_snapshot:
            if last_snapshot is not None:
                print()
            print(snapshot, flush=True)
            last_snapshot = snapshot

        if run["status"] == "completed":
            if args.fail_on_unsuccessful and run.get("conclusion") != "success":
                sys.exit(1)
            return

        time.sleep(args.interval)


if __name__ == "__main__":
    main()
