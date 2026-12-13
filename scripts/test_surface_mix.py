"""使用同版实机记录检查双 GPU 队列的归属和像素判据。"""

import json
import unittest
from pathlib import Path

from tahoe_display_pipe import verify_study
from tahoe_surface_mix import (
    inspect_pixels,
    verify,
    verify_inputs,
    verify_multiple,
    verify_output,
    verify_recovery,
)

ROOT = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/gpu-surfaces"


class SharedSurfaceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.log = (ROOT / "client.txt").read_bytes()
        cls.observed = json.loads((ROOT / "observed.json").read_bytes())
        cls.summary = json.loads((ROOT / "verified.json").read_bytes())
        lines = (ROOT / "host.txt").read_bytes().splitlines()
        cls.streams = [
            [x.split(b" ", 2)[2] for x in lines if x.startswith(f"MUX_TRACE slot={n} ".encode())]
            for n in (1, 2)
        ]

    def test_gpu_and_cpu_inputs_agree(self):
        gpu = verify(ROOT)
        cpu = verify(ROOT / "cpu")
        self.assertEqual(gpu, self.summary)
        self.assertNotIn("writer", cpu)
        self.assertEqual([p["rgb"] for p in gpu["pixels"]], [p["rgb"] for p in cpu["pixels"]])
        self.assertEqual([p["bgra"] for p in gpu["pixels"]], [p["bgra"] for p in cpu["pixels"]])

    def test_cold_restart_and_new_queues(self):
        cold = verify(ROOT / "cold")
        after = json.loads((ROOT / "cold" / "observed.json").read_bytes())
        self.assertNotEqual(self.observed["boot"], after["boot"])
        self.assertNotEqual(self.observed["vmx"], after["vmx"])
        self.assertEqual(self.observed["binaries"], after["binaries"])
        self.assertEqual(self.observed["host_binary_sha256"], after["host_binary_sha256"])
        self.assertIn("writer", cold)
        for original, restarted in zip(self.summary["pixels"], cold["pixels"], strict=True):
            self.assertEqual(original["rgb"], restarted["rgb"])
            self.assertEqual(original["bgra"], restarted["bgra"])

    def test_reject_same_pid_and_stale_upload(self):
        for edited in [
            self.log.replace(b"upload=0", b"upload=649216", 1),
            self.log.replace(b"MIX_SEED index=4", b"MIX_SEED index=3"),
            self.log.replace(b"valid=1", b"valid=0", 1),
            self.log.replace(b"INPUT_RELEASE", b"MISSING", 1),
        ]:
            with self.assertRaises(ValueError):
                verify_inputs(edited, self.streams[0], self.summary["app"]["pid"])
        with self.assertRaises(ValueError):
            verify_inputs(self.log, self.streams[0], self.summary["producer"])

    def test_producer_must_target_the_same_surfaces_and_device(self):
        app = self.summary["app"]
        source = self.summary["inputs"]
        with self.assertRaises(ValueError):
            verify_output(self.streams[1], self.log, app, list(reversed(source)))
        with self.assertRaises(ValueError):
            verify_output(self.streams[1], self.log, app | {"entry": 0}, source)
        with self.assertRaises(ValueError):
            verify_output(
                self.streams[1], self.log.replace(b"MIX_PRODUCER index=2", b"MISSING"), app, source
            )

    def test_wrong_image_fails(self):
        with self.assertRaises(ValueError):
            inspect_pixels(
                ROOT,
                self.observed["frames"],
                self.log.replace(self.summary["pixels"][0]["bgra"].encode(), b"0" * 64, 1),
            )

    def test_display_capture_and_calibration(self):
        path = ROOT.parent / "display-pipe"
        sample = json.loads((path / "observed.json").read_bytes())
        summary = verify(path)
        self.assertEqual(summary, json.loads((path / "verified.json").read_bytes()))
        study = summary["display_study"]
        self.assertEqual(study["observed_type4"], 0)
        self.assertTrue(study["loader_rejection"])
        self.assertFalse(study["window_server_queues"] or study["window_server_opens"])
        for change in ("pending", "driver", "pid", "route", "vix"):
            data = json.loads(json.dumps(sample))
            if change == "pending":
                data["access"]["restored"]["pending"] = 1
            elif change == "driver":
                data["access"]["rendered"]["entry"] += 1
            elif change == "pid":
                data["explicit"]["pid"] = summary["producer"]
            elif change == "route":
                data["samples"]["active"]["route"]["default"]["port"] = 0
            else:
                data["samples"]["resized"]["vix"] = sample["samples"]["active"]["vix"]
            with self.subTest(change=change), self.assertRaises(ValueError):
                verify_study(data, path, summary)

    def test_failed_creates_do_not_change_rendering(self):
        path = ROOT.parent / "shader-recovery"
        summary = verify(path)
        self.assertEqual(summary, json.loads((path / "verified.json").read_bytes()))
        for actual, reference in zip(summary["pixels"], self.summary["pixels"], strict=True):
            for key in ("index", "rgb", "bgra"):
                self.assertEqual(actual[key], reference[key])
        rows = [
            x.split(b" ", 2)[2]
            for x in (path / "host.txt").read_bytes().splitlines()
            if x.startswith(b"MUX_TRACE slot=2 ")
        ]
        self.assertEqual(verify_recovery(rows), summary["recovery"])
        with self.assertRaises(ValueError):
            verify_recovery([r for r in rows if not r.startswith(b"PIPELINE_REFUSED ")])
        with self.assertRaises(ValueError):
            verify_recovery([r.replace(b"seq=19", b"seq=17") for r in rows])

    def test_multiple_libraries_and_resource_first(self):
        path = ROOT.parent / "multi-library"
        summary = verify(path)
        self.assertEqual(summary, json.loads((path / "verified.json").read_bytes()))
        self.assertEqual(summary["writer"]["host"]["pipelines"], 2)
        recovery = verify(path / "recovery")
        first = verify(path / "first")
        for other in [first, recovery, self.summary]:
            for key in ("rgb", "bgra"):
                self.assertEqual(
                    [p[key] for p in summary["pixels"]], [p[key] for p in other["pixels"]]
                )
        logs = [
            r.split(b" ", 2)[2]
            for r in (path / "host.txt").read_bytes().splitlines()
            if r.startswith(b"MUX_TRACE slot=2 ")
        ]
        a, b = summary["sources"]
        original = b"fragment=%d" % b["fragment"]
        wrong = b"fragment=%d" % a["fragment"]
        with self.assertRaises(ValueError):
            verify_multiple(
                [r.replace(original, wrong) for r in logs],
                path / "client.txt",
                summary["app"],
                summary["producer"],
            )


if __name__ == "__main__":
    unittest.main()
