import importlib.util
import pathlib
import unittest
from unittest import mock

spec = importlib.util.spec_from_file_location(
    "compare", pathlib.Path(__file__).resolve().parents[1] / "benchmarks" / "compare.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class RegressionGateTest(unittest.TestCase):
    def test_repeatable_regression(self):
        rows = module.compare([{"x": 100}] * 7, [{"x": 120}] * 7)
        self.assertEqual(rows[0]["status"], "regression")

    def test_single_outlier_does_not_block(self):
        rows = module.compare([{"x": 100}] * 7, [{"x": 100}] * 6 + [{"x": 500}])
        self.assertEqual(rows[0]["status"], "pass")

    def test_noise_is_not_a_green_result(self):
        runs = [{"x": n} for n in [50, 75, 100, 125, 150, 175, 200]]
        self.assertEqual(module.compare(runs, runs)[0]["status"], "noisy")

    def test_missing_case_fails(self):
        with self.assertRaises(ValueError):
            module.compare([{"x": 100}] * 7, [{"y": 100}] * 7)

    def test_noise_adds_samples_without_discarding_history(self):
        with mock.patch.object(module, "measure", return_value={"x": 100}), mock.patch.object(
            module, "compare", side_effect=[[{"status": "noisy"}], [{"status": "pass"}]]
        ) as compare:
            results, _, pairs, attempts = module.collect_pairs(["base", "candidate"], 1000, 7, 2, .1, .1, "/tmp")
        self.assertEqual((pairs, attempts, results[0]["status"]), (14, 2, "pass"))
        self.assertEqual(len(compare.call_args.args[0]), 14)

    def test_stable_regression_never_retries(self):
        with mock.patch.object(module, "measure", return_value={"x": 100}), mock.patch.object(
            module, "compare", return_value=[{"status": "regression"}, {"status": "noisy"}]
        ):
            _, _, pairs, attempts = module.collect_pairs(["base", "candidate"], 1000, 7, 2, .1, .1, "/tmp")
        self.assertEqual((pairs, attempts), (7, 1))

    def test_persistent_noise_stays_noisy(self):
        with mock.patch.object(module, "measure", return_value={"x": 100}), mock.patch.object(
            module, "compare", return_value=[{"status": "noisy"}]
        ):
            results, _, pairs, attempts = module.collect_pairs(["base", "candidate"], 1000, 7, 2, .1, .1, "/tmp")
        self.assertEqual((pairs, attempts, results[0]["status"]), (21, 3, "noisy"))


if __name__ == "__main__":
    unittest.main()
