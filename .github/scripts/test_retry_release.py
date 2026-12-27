import unittest
from unittest.mock import patch

import retry_release as recovery


class RetryTests(unittest.TestCase):
    def setUp(self):
        self.run_data = dict(id=91, run_attempt=1, head_sha="tip", conclusion="failure")
        self.job = dict(id=42, conclusion="cancelled", runner_id=0, runner_name="", steps=[])
        self.jobs = [self.job, dict(conclusion="success"), dict(conclusion="skipped")]
        self.annotation = dict(annotation_level="failure", path=".github", message=(
            "The job was not acquired by Runner of type hosted even after multiple attempts"))
        self.latest = dict(self.run_data, status="completed")
        self.tip = dict(sha="tip")

    def simulate(self, delay=None, *, extra_annotations=(), endpoint="actions/jobs/42/rerun"):
        responses = [dict(jobs=self.jobs, total_count=len(self.jobs)), [self.annotation],
                     *extra_annotations, self.latest, dict(object=self.tip), None]
        with patch.object(recovery, "api", side_effect=responses) as api, \
                patch.object(recovery.time, "sleep") as sleep:
            recovery.retry(self.run_data)
        posts = [call.args for call in api.call_args_list if "POST" in call.args]
        if delay:
            sleep.assert_called_once_with(delay)
            self.assertEqual(posts, [(endpoint, "POST")])
        else:
            self.assertEqual(posts, [])

    def test_release_91_and_retry_limit(self):
        for attempt, delay in [(1, 60), (2, 180), (3, None)]:
            self.run_data["run_attempt"] = self.latest["run_attempt"] = attempt
            self.simulate(delay)

    def test_unrelated_failures_and_cancellations(self):
        for change in [dict(conclusion="failure"), dict(runner_id=5),
                       dict(runner_name="host"), dict(steps=[dict(name="Build")])]:
            with self.subTest(change=change), patch.dict(self.job, change):
                self.simulate()
        with patch.dict(self.annotation, message="Cancelled manually"):
            self.simulate()
        with patch.dict(self.run_data, conclusion="cancelled"):
            self.simulate()
        self.jobs.append(dict(conclusion="failure"))
        self.simulate()

    def test_release_93_retries_both_unassigned_jobs_together(self):
        self.jobs.append(dict(self.job, id=43))
        self.simulate(60, extra_annotations=[[self.annotation]],
                      endpoint="actions/runs/91/rerun-failed-jobs")

    def test_partial_rerun_cannot_authorize_run_wide_retry(self):
        self.run_data["run_attempt"] = self.latest["run_attempt"] = 2
        self.jobs.append(dict(self.job, id=43))
        self.simulate(extra_annotations=[[self.annotation]])

    def test_every_cancelled_job_requires_its_own_allocation_error(self):
        self.jobs.append(dict(self.job, id=43))
        for annotations in [[], [dict(self.annotation, message="Cancelled manually")]]:
            with self.subTest(annotations=annotations):
                self.simulate(extra_annotations=[annotations])

    def test_superseded_attempt_or_branch(self):
        with patch.dict(self.latest, run_attempt=2):
            self.simulate()
        with patch.dict(self.latest, status="in_progress"):
            self.simulate()
        self.tip["sha"] = "new"
        self.simulate()
