"""Retry releases blocked solely by hosted runner allocation failures."""

import json
import os
import subprocess
import time

MESSAGE = "The job was not acquired by Runner of type hosted even after multiple attempts"
DELAYS = {1: 60, 2: 180}


def api(path, method="GET"):
    endpoint = f"repos/{os.environ['GITHUB_REPOSITORY']}/{path}"
    data = subprocess.check_output(["gh", "api", "--method", method, endpoint])
    return json.loads(data) if data else None


def retry(run):
    attempt = run["run_attempt"]
    if attempt not in DELAYS or run["conclusion"] != "failure":
        return "No retry available."

    path = f"actions/runs/{run['id']}"
    page = api(f"{path}/attempts/{attempt}/jobs?per_page=100")
    jobs = page["jobs"]
    # Fail closed on incomplete results or ambiguous failures. GitHub reruns
    # downstream jobs (including publication) with the selected job.
    if len(jobs) != page["total_count"]:
        return "Incomplete job list."
    candidates = [j for j in jobs if j["conclusion"] not in ("success", "skipped")]
    if not candidates:
        return "No unsuccessful jobs."
    # A partial rerun can omit failures from earlier attempts. Only the
    # first attempt can authorize a run-wide retry from this job list.
    if len(candidates) > 1 and attempt != 1:
        return "Cannot retry multiple jobs after a partial rerun."
    for job in candidates:
        if (job["conclusion"] != "cancelled" or job["runner_id"] != 0
                or job["runner_name"] != "" or job["steps"] != []):
            return "Job ran or was not cancelled before allocation."

        job_id = job["id"]
        annotations = api(f"check-runs/{job_id}/annotations")
        if len(annotations) != 1 or not all(
            annotations[0].get(key) == value for key, value in
            (("annotation_level", "failure"), ("path", ".github"), ("message", MESSAGE))
        ):
            return "No unambiguous hosted runner acquisition error."

    delay = DELAYS[attempt]
    time.sleep(delay)
    latest = api(path)
    if (latest["run_attempt"] != attempt or latest["status"] != "completed"
            or latest["conclusion"] != "failure"
            or api("git/ref/heads/master")["object"]["sha"] != run["head_sha"]):
        return "Release already retried or superseded."
    # One request also reruns shared downstream jobs such as publication.
    endpoint = (f"actions/jobs/{candidates[0]['id']}/rerun" if len(candidates) == 1
                else f"{path}/rerun-failed-jobs")
    api(endpoint, "POST")
    ids = ", ".join(str(job["id"]) for job in candidates)
    return f"Requested retry {attempt}/2 for {ids} after {delay}s. {MESSAGE}"


if __name__ == "__main__":
    with open(os.environ["GITHUB_EVENT_PATH"]) as event:
        release = json.load(event)["workflow_run"]
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
        print(f"Release run {release['id']}, attempt {release['run_attempt']}", file=summary)
        print(retry(release), file=summary)
