"""Unit tests for cmr-bench.py. Everything runs against fakes; no block device is opened.

    python3 -m unittest benchmarks/cmr/test_cmr_bench.py
"""

import argparse
import contextlib
import fcntl
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import signal
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("cmr_bench", HERE / "cmr-bench.py")
cb = importlib.util.module_from_spec(_spec)
sys.modules["cmr_bench"] = cb
_spec.loader.exec_module(cb)

GiB, MiB, KiB = cb.GiB, cb.MiB, cb.KiB
HDD = [f"/dev/disk/by-id/wwn-0x5000fa4e0000000{i}" for i in range(1, 5)]
OPTANE = "/dev/disk/by-id/nvme-FAKE_P4801X"
NR_ZONES = 1024  # smaller than an HC620 to keep the fake zone reports short


def fixture(n_hdd=3, optane=True, **overrides):
    fx = cb.hc620_fixture(HDD[:n_hdd], OPTANE if optane else None)
    for d in fx["devices"].values():
        if d["kind"] == "hdd":
            d["nr_zones"] = NR_ZONES
    for path, changes in overrides.items():
        fx["devices"][path].update(changes)
    return fx


def parse_run(*extra, n_hdd=3, optane=True):
    argv = ["run"]
    for p in HDD[:n_hdd]:
        argv += ["--hdd", p]
    if optane:
        argv += ["--optane", OPTANE]
    args = cb.build_parser().parse_args(argv + list(extra))
    error = cb.validate_run_args(args)
    if error:
        raise ValueError(error)
    return args


def inspect(fx, *extra, n_hdd=3, optane=True):
    args = parse_run(*extra, n_hdd=n_hdd, optane=optane)
    system = cb.FakeSystem(fx)
    devices, problems = cb.inspect_all(system, args)
    return args, system, devices, problems


# ---------------------------------------------------------------------------
# Synthetic outputs


def lat(p50_ms, p99_ms, p999_ms=None):
    p999_ms = p999_ms or p99_ms * 1.5
    pct = {"50.000000": p50_ms * 1e6, "90.000000": p99_ms * 0.8e6, "99.000000": p99_ms * 1e6,
           "99.900000": p999_ms * 1e6, "99.990000": p999_ms * 1e6}
    return {"min": 1, "max": p999_ms * 1e6, "mean": p50_ms * 1e6, "N": 1000,
            "percentile": {k: int(v) for k, v in pct.items()}}


def ddir(bw=0, iops=0.0, p50=1.0, p99=2.0):
    return {"bw_bytes": int(bw), "iops": iops, "total_ios": 1000, "lat_ns": lat(p50, p99)}


def fio_job(name, write=None, read=None):
    return {"jobname": name, "error": 0, "write": write or ddir(0, 0, 0, 0),
            "read": read or ddir(0, 0, 0, 0), "sync": {"total_ios": 0, "lat_ns": {"N": 0}}}


def commit_json(rate, p99, bs=65536, members=0):
    out = {"tool": "cmr-commit-driver", "commits": int(rate * 60), "commit_rate": rate,
           "bw_bytes": rate * bs, "commit_lat_ns": lat(p99 / 3, p99)}
    if members:
        out["members"] = [{"commit_lat_ns": lat(p99 / 4, p99 * 0.8)} for _ in range(members)]
    return out


def opt(argv, name):
    if name in argv:
        return argv[argv.index(name) + 1]
    return next((a.split("=", 1)[1] for a in argv if a.startswith(name + "=")), None)


class FakeFio:
    """fio stand-in for FakeSystem: C1/C3 jobs and the C4 SMR stream."""

    def __init__(self, smr_bw=200e6, mixed_smr_bw=180e6):
        self.smr_bw, self.mixed_smr_bw = smr_bw, mixed_smr_bw
        self.calls = []

    def __call__(self, argv):
        self.calls.append(argv)
        jobs, current = [], None
        for a in argv:
            if a.startswith("--name="):
                current = {"name": a.split("=", 1)[1]}
                jobs.append(current)
            elif current is not None and a.startswith("--"):
                k, _, v = a[2:].partition("=")
                current[k] = v
        out = []
        mixed = "-mix" in opt(argv, "--output")
        for j in jobs:
            if j["name"] == "smr":
                out.append(fio_job("smr", write=ddir(self.mixed_smr_bw if mixed else self.smr_bw, 190)))
            elif j["rw"] == "randread":
                out.append(fio_job(j["name"], read=ddir(4e5, 100, 8, 20)))
            else:
                out.append(fio_job(j["name"], write=ddir(1e7, 150, 3, 8)))
        Path(opt(argv, "--output")).write_text("fio: a warning\n" + json.dumps({"jobs": out}))
        return 0


class FakeDriver:
    """commit-driver stand-in: standalone runs commit at `standalone`/s; paced runs reach
    `share` x the requested rate."""

    def __init__(self, standalone=100.0, p99=8.0, log_p99=12.0, share=1.0):
        self.standalone, self.p99, self.log_p99, self.share = standalone, p99, log_p99, share
        self.calls = []

    def __call__(self, argv):
        self.calls.append(argv)
        rate = opt(argv, "--rate")
        devices = [argv[i + 1] for i, a in enumerate(argv) if a == "--device"]
        got = float(rate) * self.share if rate else self.standalone
        p99 = self.log_p99 if rate else self.p99
        data = commit_json(got, p99, int(opt(argv, "--bs")), len(devices) if len(devices) > 1 else 0)
        Path(opt(argv, "--output")).write_text(json.dumps(data))
        return 0


# ---------------------------------------------------------------------------


class ParsingTests(unittest.TestCase):
    def test_sizes_and_lists(self):
        self.assertEqual(cb.parse_size("4k"), 4096)
        self.assertEqual(cb.parse_size("16KiB"), 16 * KiB)
        self.assertEqual(cb.parse_size("131G"), 131 * GiB)
        self.assertEqual(cb.parse_span("all"), "all")
        self.assertEqual(cb.parse_mix("70/30"), (70, 30))
        for bad in ("70/20", "0/100", "x"):
            with self.assertRaises(ValueError):
                cb.parse_mix(bad)
        with self.assertRaises(ValueError):
            cb.parse_size("12q")
        self.assertEqual(cb.size_label(131 * GiB), "131g")
        self.assertEqual(cb.size_label(64 * KiB), "64k")

    def test_defaults_are_dry_run_and_plan_values(self):
        args = parse_run()
        self.assertFalse(args.execute)
        self.assertEqual(args.wce, [1, 0])
        self.assertEqual(args.spans, [GiB, 16 * GiB, "all"])
        self.assertEqual(args.c1_bs, [4 * KiB, 16 * KiB, 64 * KiB])
        self.assertEqual(args.qd, [1, 32])
        self.assertEqual(args.log_kib, [4, 16, 64, 256, 1024])
        self.assertEqual(args.c4_mixes, [(70, 30), (50, 50)])
        self.assertEqual(args.commit_mode, "fsync")
        self.assertTrue(args.results.startswith("/var/tmp/taushora-cmr-"))
        rep = cb.build_parser().parse_args(["report", "x"])
        self.assertEqual((rep.decision_mode, rep.max_commit_p99_ms, rep.max_smr_loss_pct,
                          rep.max_share_error), ("fsync", 20.0, 15.0, 5.0))

    def test_execute_requires_confirmation(self):
        with self.assertRaisesRegex(ValueError, "i-understand"):
            parse_run("--execute")
        self.assertTrue(parse_run("--execute", "--i-understand-this-destroys-data").execute)
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as e:
            cb.main(["run", "--hdd", HDD[0], "--execute"])
        self.assertEqual(e.exception.code, 2)

    def test_driver_requires_confirmation(self):
        with contextlib.redirect_stderr(io.StringIO()):
            rc = cb.main(["commit-driver", "--device", "/dev/null", "--mode", "fsync", "--bs", "4096",
                          "--offset", "0", "--size", "4096", "--runtime", "1", "--output", "/nonexistent"])
        self.assertEqual(rc, 1)

    def test_dry_run_and_execute_are_exclusive(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            cb.build_parser().parse_args(["run", "--hdd", HDD[0], "--dry-run", "--execute"])

    def test_device_paths_must_be_explicit_by_id(self):
        for bad in ("/dev/sdb", "/dev/disk/by-path/pci-0000", "/dev/disk/by-id/", "sdb"):
            args = cb.build_parser().parse_args(["run", "--hdd", bad])
            self.assertIn("by-id", cb.validate_run_args(args))
        self.assertIn("--hdd", cb.validate_run_args(cb.build_parser().parse_args(["run"])))
        args = cb.build_parser().parse_args(["run", "--hdd", HDD[0], "--hdd", HDD[0]])
        self.assertIn("more than once", cb.validate_run_args(args))

    def test_fake_sysfs_is_dry_run_only(self):
        with self.assertRaisesRegex(ValueError, "dry runs only"):
            parse_run("--execute", "--i-understand-this-destroys-data", "--fake-sysfs", "x.json")

    def test_other_validation(self):
        for extra, msg in ((["--experiments", "C1,C9"], "subset"), (["--log-modes", "o_sync"], "fsync"),
                           (["--fua", "2"], "--fua"), (["--c5-ways", "1"], "c5-ways"),
                           (["--c1-bs", "1000"], "4 KiB"), (["--wce", "on,on"], "twice"),
                           (["--runtime", "0"], "runtime")):
            with self.assertRaisesRegex(ValueError, msg):
                parse_run(*extra)


class ZoneTests(unittest.TestCase):
    REPORT = """\
  start: 0x000000000, len 0x080000, cap 0x080000, wptr 0x000000 reset:0 non-seq:0, zcond: 0(nw) [type: 1(CONVENTIONAL)]
  start: 0x000080000, len 0x080000, cap 0x080000, wptr 0x000000 reset:0 non-seq:0, zcond: 0(nw) [type: 1(CONVENTIONAL)]
  start: 0x000100000, len 0x080000, cap 0x080000, wptr 0x000800 reset:0 non-seq:0, zcond: 2(oi) [type: 2(SEQ_WRITE_REQUIRED)]
  start: 0x000180000, len 0x080000, cap 0x080000, wptr 0x000000 reset:0 non-seq:0, zcond:15(of) [type: 2(SEQ_WRITE_REQUIRED)]
  start: 0x000200000, len 0x080000, wptr 0x000000 reset:0 non-seq:0, zcond: 1(em) [type: 2(SEQ_WRITE_REQUIRED)]
"""
    Z = 256 * MiB

    def test_parse(self):
        zones = cb.parse_blkzone_report(self.REPORT)
        self.assertEqual(len(zones), 5)
        self.assertEqual(zones[1].start, self.Z)
        self.assertEqual(zones[2].wptr, 0x800 * 512)
        self.assertEqual(zones[3].cond, 15)
        self.assertEqual(zones[4].capacity, self.Z)  # old util-linux without "cap"
        self.assertEqual(cb.conventional_prefix(zones), 2 * self.Z)
        with self.assertRaises(cb.HarnessError):
            cb.parse_blkzone_report("garbage\n")

    def test_ranges(self):
        zones = cb.parse_blkzone_report(self.REPORT)
        Z = self.Z
        self.assertEqual(cb.check_zone_range(zones, 0, 2 * Z, "conventional"), [])
        self.assertEqual(cb.check_zone_range(zones, 4096, Z + 8192, "conventional"), [])
        self.assertTrue(cb.check_zone_range(zones, Z, 2 * Z + 4096, "conventional"))
        self.assertEqual(cb.check_zone_range(zones, 2 * Z, 3 * Z, "sequential"), [])
        self.assertTrue(cb.check_zone_range(zones, 2 * Z + 4096, 3 * Z, "sequential"))
        self.assertTrue(cb.check_zone_range(zones, 2 * Z, 3 * Z - 4096, "sequential"))
        self.assertTrue(any("offline" in p for p in cb.check_zone_range(zones, 3 * Z, 4 * Z, "sequential")))
        self.assertTrue(any("gap" in p for p in cb.check_zone_range(zones, 4 * Z, 6 * Z, "sequential")))
        self.assertTrue(cb.check_zone_range(zones, 0, Z, "sequential"))


class GuardTests(unittest.TestCase):
    def assertRefused(self, fx, pattern, *extra, **kw):
        args, system, devices, problems = inspect(fx, *extra, **kw)
        if not problems and all(d.zones or d.kind != "hdd" for d in devices.values()):
            try:
                problems = cb.verify_ranges(devices, cb.build_plan(args, devices))
            except cb.PlanError as e:
                problems = [str(e)]
        self.assertTrue(any(re.search(pattern, p) for p in problems), problems)
        return problems

    def test_healthy_devices_pass(self):
        args, system, devices, problems = inspect(fixture())
        self.assertEqual(problems, [])
        hdd0 = devices["hdd0"]
        self.assertEqual(hdd0.conventional_bytes, 131 * GiB)
        self.assertEqual(hdd0.zone_bytes, 256 * MiB)
        self.assertEqual(hdd0.wce, 1)
        self.assertEqual(hdd0.identity["serial"], "FAKE0000")
        self.assertEqual(cb.verify_ranges(devices, cb.build_plan(args, devices)), [])

    def test_partitions(self):
        self.assertRefused(fixture(**{HDD[0]: {"partitions": ["sdb1"]}}), "partitions")

    def test_holders(self):
        self.assertRefused(fixture(**{HDD[1]: {"holders": ["dm-3"]}}), "holders")

    def test_mounted_disk_and_partition(self):
        self.assertRefused(fixture(**{HDD[0]: {"mounts": [{"target": "/mnt/x"}]}}), "mounted at /mnt/x")
        fx = fixture(**{HDD[0]: {"partitions": ["sdb1"],
                                 "mounts": [{"target": "/srv", "source": "/dev/sdb1", "dev": "8:17"}]}})
        self.assertRefused(fx, "mounted at /srv")

    def test_mount_by_dev_t_only(self):
        fx = fixture(**{HDD[0]: {"mounts": [{"target": "/data", "source": "/dev/mapper/x", "dev": "8:16"}]}})
        self.assertRefused(fx, "mounted at /data")

    def test_swap(self):
        self.assertRefused(fixture(**{HDD[2]: {"swap": True}}), "swap on /dev/sdd")

    def test_signatures(self):
        self.assertRefused(fixture(**{HDD[0]: {"signatures": ["xfs"]}}), "wipefs finds signatures: xfs")

    def test_hdd_must_be_host_managed(self):
        self.assertRefused(fixture(**{HDD[0]: {"zoned": "none"}}), "not 'host-managed'")

    def test_optane_must_not_be_zoned(self):
        self.assertRefused(fixture(**{OPTANE: {"zoned": "host-managed", "zone_bytes": 256 * MiB,
                                               "nr_zones": 10, "conventional_zones": 0}}),
                           "expected 'none'")

    def test_wce_must_be_changeable(self):
        self.assertRefused(fixture(**{HDD[0]: {"wce_changeable": False}}), "not changeable")
        args, system, devices, problems = inspect(fixture(**{HDD[0]: {"wce_changeable": False}}),
                                                  "--wce", "on")
        self.assertEqual(problems, [])

    def test_unreadable_wce(self):
        self.assertRefused(fixture(**{HDD[0]: {"wce": None}}), "cannot read the WCE")

    def test_stale_kernel_write_cache(self):
        self.assertRefused(fixture(**{HDD[1]: {"kernel_wce": 0}}),
                           r"hdd1 .*queue/write_cache is 'write through' but WCE=1; rescan")

    def test_same_serial_or_wwn_on_two_roles(self):
        # A dual-ported SAS disk seen through two paths: different nodes, same identity.
        self.assertRefused(fixture(**{HDD[1]: {"serial": "FAKE0000"}}),
                           "hdd1 and hdd0 are the same device \\(serial")
        self.assertRefused(fixture(**{HDD[2]: {"wwn": "0x5000fa4e00000000"}}),
                           "hdd2 and hdd0 are the same device \\(wwn")
        args, system, devices, problems = inspect(fixture(**{HDD[1]: {"serial": "", "wwn": None},
                                                             HDD[2]: {"serial": "", "wwn": None}}))
        self.assertEqual(problems, [])  # empty identities are not duplicates

    def test_conventional_gap_inside_span(self):
        fx = fixture(**{HDD[0]: {"conventional_gaps": [100]}})
        self.assertRefused(fx, "exceeds the available 25 GiB", "--spans", "1G,16G,131G")
        args, system, devices, problems = inspect(fx)
        plan = cb.build_plan(args, devices)
        self.assertEqual(cb.verify_ranges(devices, plan), [])
        self.assertTrue(any("only the first 25 GiB are contiguous" in n for n in plan.notes))
        self.assertRefused(fixture(**{HDD[1]: {"conventional_gaps": [2]}}),
                           "hdd1 conventional prefix is smaller than --log-size")

    def test_verify_ranges_against_zone_report(self):
        args, system, devices, problems = inspect(fixture())
        plan = cb.build_plan(args, devices)
        hdd1 = devices["hdd1"]
        hdd1.zones[2] = cb.dataclasses.replace(hdd1.zones[2], type=cb.ZONE_SEQ_REQUIRED)
        hdd0 = devices["hdd0"]
        hdd0.zones[-1] = cb.dataclasses.replace(hdd0.zones[-1], type=cb.ZONE_CONVENTIONAL)
        hdd0.zones[-2] = cb.dataclasses.replace(hdd0.zones[-2], cond=0xF)
        problems = cb.verify_ranges(devices, plan)
        self.assertTrue(any(re.search(r"hdd1: C5 mirrored log region .*not conventional", p)
                            for p in problems), problems)
        self.assertTrue(any(re.search(r"hdd0: C4 SMR stream.*(offline|not sequential)", p)
                            for p in problems), problems)

    def test_span_larger_than_prefix(self):
        self.assertRefused(fixture(), "exceeds", "--spans", "132G")

    def test_c4_zones_must_be_sequential(self):
        self.assertRefused(fixture(), "overlap|not sequential|type 1", "--c4-smr-zones", "600")

    def test_not_a_symlink(self):
        args = parse_run(n_hdd=1, optane=False)
        devices, problems = cb.inspect_all(cb.FakeSystem(fixture(n_hdd=0, optane=False)), args)
        self.assertTrue(any("does not exist" in p for p in problems))

    def test_partition_names_and_targets(self):
        dev, problems = cb.inspect_device(cb.FakeSystem(fixture()), "hdd0", "hdd",
                                          "/dev/disk/by-id/wwn-0x5000-part1", [1])
        self.assertTrue(any("partition" in p for p in problems))
        fx = fixture(**{HDD[0]: {"partitions": ["sdb1"]}})
        fx["links"] = {"/dev/disk/by-id/ata-SOMETHING": "/dev/sdb1"}
        dev, problems = cb.inspect_device(cb.FakeSystem(fx), "hdd0", "hdd",
                                          "/dev/disk/by-id/ata-SOMETHING", [1])
        self.assertTrue(any("is a partition" in p for p in problems), problems)

    def test_same_disk_twice(self):
        fx = fixture()
        fx["links"] = {HDD[3]: "/dev/sdb"}
        args = cb.build_parser().parse_args(["run", "--hdd", HDD[0], "--hdd", HDD[3]])
        cb.validate_run_args(args)
        devices, problems = cb.inspect_all(cb.FakeSystem(fx), args)
        self.assertTrue(any("same device" in p for p in problems), problems)

    def test_main_refuses_and_exits_nonzero(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp, "fx.json")
            path.write_text(json.dumps(fixture(**{HDD[0]: {"signatures": ["ext4"]}})))
            out = io.StringIO()
            argv = ["run", "--fake-sysfs", str(path), "--results", f"{tmp}/res"]
            for p in HDD[:3]:
                argv += ["--hdd", p]
            self.assertEqual(cb.main(argv, out), 1)
            self.assertIn("Guard: REFUSED", out.getvalue())
            self.assertFalse(Path(tmp, "res").exists())


class PlanTests(unittest.TestCase):
    def plan(self, *extra, n_hdd=3, optane=True):
        args, system, devices, problems = inspect(fixture(n_hdd=n_hdd, optane=optane), *extra,
                                                  n_hdd=n_hdd, optane=optane)
        self.assertEqual(problems, [])
        return args, devices, cb.build_plan(args, devices)

    def count(self, plan):
        out = {}
        for s in plan.steps:
            if s.kind == "run":
                out[s.experiment] = out.get(s.experiment, 0) + 1
        return out

    def runs(self, plan):
        return {s.run_id: s for s in plan.steps if s.kind == "run"}

    def test_protected_extent(self):
        args, devices, plan = self.plan("--protected-mix", "--optane-offset", "1088M",
                                        "--optane-length", "8G", "--optane-spans", "1G,all")
        self.assertEqual(self.count(plan)["C4"], 14)
        for step in self.runs(plan).values():
            cb.check_step_ranges(step, plan)
            if step.experiment == "C6":
                for _, start, end, _ in step.regions():
                    self.assertEqual(start, 1088 * MiB)
                    self.assertLessEqual(end, start + 8 * GiB)
            if step.experiment == "C4" and step.params.get("ways"):
                ref = self.runs(plan)[step.log.rate_ref]
                self.assertEqual(ref.experiment, "C5")
                self.assertEqual(ref.log.roles, step.log.roles)
        for flags in [("--optane-length", "8G"), ("--optane-offset", "1"),
                      ("--protected-mix", "--experiments", "C4")]:
            with self.assertRaises(cb.PlanError):
                self.plan(*flags)

    def test_full_matrix(self):
        args, devices, plan = self.plan()
        # C1: 3 bs x 2 qd x 2 fua x 3 spans x 2 WCE; C2: 5 N x 2 modes x 2 WCE; C3: 2 qd x 3 spans
        # x 2 WCE; C4: (baseline + 2 mixes) x 2 WCE, rate reference from C2; C5: (2 + 3 way)
        # x 2 WCE; C6: C1 (3 x 2 x 2 x 2 spans) + C2 (5 x 2).
        self.assertEqual(self.count(plan), {"C1": 72, "C2": 20, "C3": 12, "C4": 6, "C5": 4, "C6": 34})
        self.assertEqual(len(self.runs(plan)), sum(self.count(plan).values()))
        self.assertEqual(plan.wce_roles, ["hdd0", "hdd1", "hdd2"])

    def test_every_write_is_inside_a_verified_range(self):
        args, devices, plan = self.plan()
        for step in plan.steps:
            cb.check_step_ranges(step, plan)
            for role, start, end, zone in step.regions():
                self.assertGreater(end, start)
                if devices[role].kind == "hdd":
                    self.assertEqual(start % devices[role].zone_bytes, 0)
        tampered = next(s for s in plan.steps if s.experiment == "C1")
        tampered.jobs[0].size += 256 * MiB * 600
        with self.assertRaisesRegex(cb.HarnessError, "outside the verified"):
            cb.check_step_ranges(tampered, plan)
        c2 = next(s for s in plan.steps if s.experiment == "C2")
        c2.log.zone = "sequential"
        with self.assertRaisesRegex(cb.HarnessError, "outside the verified sequential"):
            cb.check_step_ranges(c2, plan)
        c5 = next(s for s in plan.steps if s.experiment == "C5")
        c5.log.size += GiB * 200
        with self.assertRaisesRegex(cb.HarnessError, "outside"):
            cb.check_step_ranges(c5, plan)

    def test_c4_mixes_are_relative_to_the_c2_commit_rate(self):
        args, devices, plan = self.plan()
        hdd0 = devices["hdd0"]
        for i, step in enumerate(plan.steps):
            if step.experiment == "C4":
                reset = plan.steps[i - 1]
                self.assertEqual(reset.kind, "zone-reset")
                smr = step.jobs[0]
                self.assertEqual((smr.name, smr.rw, smr.zone), ("smr", "write", "sequential"))
                self.assertEqual((reset.start, reset.end), (smr.offset, smr.offset + smr.size))
                self.assertEqual(smr.offset, (NR_ZONES - 128) * hdd0.zone_bytes)
                self.assertEqual(smr.offset + smr.size, hdd0.size)
        mixes = [s for s in plan.steps if s.experiment == "C4" and s.params["kind"] == "mix"]
        self.assertEqual([s.params["mix"] for s in mixes], [[70, 30], [50, 50]] * 2)
        self.assertEqual([(s.log.rate_ref, s.log.rate_pct) for s in mixes[:2]],
                         [("c2-wce1-fsync-n64k", 30), ("c2-wce1-fsync-n64k", 50)])
        self.assertEqual(mixes[2].log.rate_ref, "c2-wce0-fsync-n64k")
        ids = [s.run_id for s in plan.steps]
        self.assertLess(ids.index("c2-wce1-fsync-n64k"), ids.index(mixes[0].run_id))
        drv = cb.driver_argv(args, mixes[0], devices, "/r", rate=42.5)
        self.assertEqual(drv[drv.index("--rate") + 1], "42.500")
        self.assertEqual(drv[drv.index("--mode") + 1], "fsync")
        self.assertIn("<30% of the commit rate of c2-wce1-fsync-n64k>",
                      cb.driver_argv(args, mixes[0], devices, "/r"))
        # Without C2 in the plan, C4 measures its own standalone reference first.
        args, devices, plan = self.plan("--experiments", "C4")
        self.assertEqual(self.count(plan), {"C4": 8})
        ref = next(s for s in plan.steps if s.params.get("kind") == "log-only")
        mix = next(s for s in plan.steps if s.params.get("kind") == "mix")
        self.assertEqual(mix.log.rate_ref, ref.run_id)
        self.assertLess(plan.steps.index(ref), plan.steps.index(mix))

    def test_wce_steps_bracket_each_state(self):
        args, devices, plan = self.plan()
        wce = [(i, s.role, s.value) for i, s in enumerate(plan.steps) if s.kind == "wce"]
        self.assertEqual([(r, v) for _, r, v in wce],
                         [("hdd0", 1), ("hdd1", 1), ("hdd2", 1), ("hdd0", 0), ("hdd1", 0), ("hdd2", 0)])
        for i, step in enumerate(plan.steps):
            if step.kind == "run" and step.params.get("wce") is not None:
                last = max(j for j, _, _ in wce if j < i)
                self.assertEqual(plan.steps[last].value, step.params["wce"])
        cmds = cb.step_commands(args, plan.steps[0], devices, "/r")
        self.assertIn("echo 1 > /sys/block/sdb/device/rescan", cmds)

    def test_command_rendering(self):
        args, devices, plan = self.plan()
        by_id = self.runs(plan)
        fio = lambda rid: cb.fio_argv(args, by_id[rid], devices, "/r")
        fua = fio("c1-wce1-bs16k-qd32-fua1-span16g")
        for o in ("--sync=dsync", "--rw=randwrite", "--bs=16384", "--iodepth=32",
                  "--size=17179869184", "--zonemode=zbd", "--output-format=json",
                  "--allow_mounted_write=0", "--time_based=1", "--runtime=60", "--ramp_time=10",
                  "--filename=/dev/sdb"):
            self.assertIn(o, fua)
        self.assertFalse(any("by-id" in a for a in fua))  # fio gets the verified node
        self.assertNotIn("--sync=dsync", fio("c1-wce1-bs16k-qd32-fua0-span16g"))
        self.assertIn("--rw=randread", fio("c3-wce0-bs4k-qd32-span131g"))
        optane = fio("c6-c1-bs4k-qd1-fua1-span1g")
        self.assertIn("--filename=/dev/nvme0n1", optane)
        self.assertNotIn("--zonemode=zbd", optane)
        drv = lambda rid: cb.driver_argv(args, by_id[rid], devices, "/r")
        c2 = drv("c2-wce0-fua-n1m")
        self.assertEqual([c2[c2.index(k) + 1] for k in ("--mode", "--bs", "--offset", "--size", "--device")],
                         ["fua", str(MiB), "0", str(GiB), "/dev/sdb"])
        self.assertNotIn("--rate", c2)
        c5 = drv("c5-wce1-ways3-fsync-n64k")
        self.assertEqual([c5[i + 1] for i, a in enumerate(c5) if a == "--device"],
                         ["/dev/sdb", "/dev/sdc", "/dev/sdd"])
        self.assertEqual(by_id["c6-c2-fsync-n4k"].log.roles, ["optane"])

    def test_optional_experiments(self):
        args, devices, plan = self.plan(n_hdd=1, optane=False)
        self.assertEqual(set(self.count(plan)), {"C1", "C2", "C3", "C4"})
        self.assertEqual(plan.wce_roles, ["hdd0"])
        with self.assertRaisesRegex(cb.PlanError, "C5 needs"):
            self.plan("--experiments", "C5", n_hdd=1, optane=False)
        with self.assertRaisesRegex(cb.PlanError, "C6 needs"):
            self.plan("--experiments", "C6", n_hdd=1, optane=False)
        args, devices, plan = self.plan("--experiments", "c2", n_hdd=2, optane=False)
        self.assertEqual(self.count(plan), {"C2": 20})
        self.assertIn("unused", plan.notes[0])
        args, devices, plan = self.plan(n_hdd=2, optane=False)
        self.assertEqual(self.count(plan)["C5"], 2)
        self.assertTrue(any("3" in n for n in plan.notes))

    def test_custom_matrix(self):
        args, devices, plan = self.plan("--wce", "off", "--experiments", "C1", "--spans", "all",
                                        "--c1-bs", "4k", "--qd", "1", "--fua", "1", "--runtime", "5",
                                        "--ramp", "1")
        self.assertEqual(list(self.runs(plan)), ["c1-wce0-bs4k-qd1-fua1-span131g"])
        self.assertEqual(cb.estimate_seconds(args, plan), 8 + 10)


class DriverTests(unittest.TestCase):
    """The commit driver against regular files (test-only path: no O_DIRECT)."""

    def run_driver(self, files, **kw):
        out = Path(files[0]).with_suffix(".json")
        args = argparse.Namespace(device=[str(f) for f in files], mode=kw.get("mode", "fsync"),
                                  bs=4096, offset=8192, size=16384, runtime=1, ramp=0,
                                  rate=kw.get("rate", 0.0), max_samples=kw.get("max_samples", 1000),
                                  output=str(out))
        self.assertEqual(cb.commit_driver(args, allow_regular=True), 0)
        return json.loads(out.read_text())

    def test_paced_commits_stay_in_range(self):
        with tempfile.TemporaryDirectory() as tmp:
            f = Path(tmp, "dev")
            f.write_bytes(bytes(64 * KiB))
            data = self.run_driver([f], rate=40.0)
            self.assertAlmostEqual(data["commit_rate"], 40.0, delta=6.0)
            self.assertEqual(data["commit_lat_ns"]["N"], data["commits"])
            self.assertIn("99.000000", data["commit_lat_ns"]["percentile"])
            self.assertGreater(data["sync_lat_ns"]["N"], 0)
            content = f.read_bytes()
            self.assertEqual(content[:8192], bytes(8192))
            self.assertEqual(content[8192 + 16384:], bytes(len(content) - 8192 - 16384))
            self.assertNotEqual(content[8192:8192 + 16384], bytes(16384))

    def test_mirror_and_sample_cap(self):
        with tempfile.TemporaryDirectory() as tmp:
            files = [Path(tmp, f"m{i}") for i in range(2)]
            for f in files:
                f.write_bytes(bytes(32 * KiB))
            data = self.run_driver(files, mode="fua", max_samples=50)
            self.assertEqual(data["commits"], 50)
            self.assertTrue(data["truncated"])
            self.assertEqual(len(data["members"]), 2)

    def test_refuses_non_block_devices(self):
        args = argparse.Namespace(device=["/dev/null"], mode="fsync", bs=4096, offset=0, size=4096,
                                  runtime=1, ramp=0, rate=0, max_samples=10, output="/nonexistent")
        with self.assertRaisesRegex(cb.HarnessError, "not a block device"):
            cb.commit_driver(args)


class ExecuteTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def setup_run(self, *extra, fx=None):
        args = parse_run("--results", str(self.root / "res"), "--lock-file", str(self.root / "lock"),
                         "--execute", "--i-understand-this-destroys-data", *extra)
        system = cb.FakeSystem(fx or fixture())
        devices, problems = cb.inspect_all(system, args)
        self.assertEqual(problems, [])
        plan = cb.build_plan(args, devices)
        self.assertEqual(cb.verify_ranges(devices, plan), [])
        system.fio_hook, system.driver_hook = FakeFio(), FakeDriver()
        return args, system, devices, plan

    def execute(self, args, system, devices, plan):
        out = io.StringIO()
        return cb.Executor(system, args, devices, plan, out), out

    def sdparm_sets(self, system):
        return [a for a in system.executed if a[0] == "sdparm"]

    def assertRestored(self, system, value=1):
        self.assertTrue(all(system.devices[p]["wce"] == value for p in HDD[:3]))
        last = self.sdparm_sets(system)[-1]
        self.assertEqual(last[1], f"--set=WCE={value}")

    def test_dry_run_touches_nothing(self):
        path = self.root / "fx.json"
        path.write_text(json.dumps(fixture()))
        argv = ["run", "--fake-sysfs", str(path), "--results", str(self.root / "res"),
                "--lock-file", str(self.root / "lock"), "--optane", OPTANE]
        for p in HDD[:3]:
            argv += ["--hdd", p]
        args = cb.build_parser().parse_args(argv)
        cb.validate_run_args(args)
        system = cb.FakeSystem(json.loads(path.read_text()))
        out = io.StringIO()
        self.assertEqual(cb.main_run(args, out, system), 0)
        self.assertEqual(system.executed, [])
        self.assertEqual(sorted(os.listdir(self.root)), ["fx.json"])
        for argv in system.queried:
            self.assertIn(argv[0], {"lsblk", "wipefs", "blkzone", "sdparm"})
            self.assertNotIn("reset", argv)
            self.assertFalse(any(a.startswith("--set") or a in ("-a", "--all") for a in argv))
        text = out.getvalue()
        self.assertIn("DRY RUN", text)
        self.assertIn("Summary: 148 runs", text)
        self.assertIn("ioctl(BLKRESETZONE", text)
        self.assertNotIn("FAKE0000", text)  # serial numbers stay in the results directory

    def test_protected_report_requires_complete_matrix(self):
        args, system, devices, plan = self.setup_run("--protected-mix", "--wce", "on")
        ex, out = self.execute(args, system, devices, plan)
        self.assertEqual(ex.run(), 0, out.getvalue())
        res = self.root / "res"
        rep = io.StringIO()
        cb.main(["report", str(res)], rep)
        self.assertIn("staging candidate", rep.getvalue())
        (res / "runs/c4-wce1-ways2-mix70-30.meta.json").unlink()
        rep = io.StringIO()
        cb.main(["report", str(res)], rep)
        self.assertIn("retain minimal WAL", rep.getvalue())

    def test_scsi_data_error_stops_and_restores(self):
        args, system, devices, plan = self.setup_run("--experiments","C2","--wce","off")
        ex, out = self.execute(args, system, devices, plan)
        ex.scsi = lambda: {"hdd0": [len(system.driver_hook.calls), 0]}
        with self.assertRaisesRegex(cb.HarnessError, "SCSI counters changed"):
            ex.run()
        self.assertEqual(system.devices[HDD[0]]["wce"], 1)
        status = json.loads((self.root/"res/wce.json").read_text())
        self.assertEqual(len(status["rescans"]), 2)
        self.assertEqual(status["rescans"][0]["before"], {"hdd0":[0,0]})

    def test_successful_run_and_report(self):
        args, system, devices, plan = self.setup_run()
        ex, out = self.execute(args, system, devices, plan)
        self.assertEqual(ex.run(), 0, out.getvalue())
        res = self.root / "res"
        self.assertEqual(oct(res.stat().st_mode & 0o777), "0o700")
        for name in ("run.json", "devices.json", "wce.json", "commands.log"):
            self.assertTrue((res / name).exists(), name)
        self.assertEqual(json.loads((res / "devices.json").read_text())["hdd0"]["identity"]["serial"],
                         "FAKE0000")
        wce = json.loads((res / "wce.json").read_text())
        self.assertEqual(wce["original"], {"hdd0": 1, "hdd1": 1, "hdd2": 1})
        self.assertTrue(all(t["kernel"] == cb.kernel_cache_name(t["value"]) for t in wce["transitions"]))
        self.assertTrue(all(r["read_back"] == 1 and r["kernel"] == "write back"
                            for r in wce["restored"].values()))
        self.assertRestored(system)
        meta = json.loads((res / "runs" / "c4-wce1-mix70-30.meta.json").read_text())
        self.assertEqual(meta["ref_rate"], 100.0)
        self.assertAlmostEqual(meta["rate"], 30.0)
        self.assertEqual(meta["queue"], {"hdd0": {"fua": "1", "write_cache": "write back"}})
        self.assertEqual(set(meta["argv"]), {"fio", "driver"})
        self.assertIn("ioctl BLKRESETZONE /dev/sdb", (res / "commands.log").read_text())
        self.assertIn(["write", "/sys/block/sdb/device/rescan", "1"], system.executed)

        rep = io.StringIO()
        rc = cb.main(["report", str(res)], rep)
        text = rep.getvalue()
        self.assertEqual(rc, 0, text)
        self.assertIn("FAKE DATA", text)
        self.assertIn("VERDICT: retain minimal WAL", text)
        self.assertNotIn("FAKE0000", text)
        self.assertNotIn("by-id", text)
        for title in ("C1 random write", "C2 log append", "C3 4 KiB random read", "C4 far SMR",
                      "C5 mirrored", "C6 Optane"):
            self.assertIn(title, text)
        self.assertRegex(text, r"wce=on .*C2 p99 8\.00 ms \[pass\].*C4 log p99 12\.00 ms \[pass\]"
                               r".*SMR loss 10\.0% \[pass\].*rule holds")
        self.assertRegex(text, r"70/30 .*30\.0/30\s+yes")
        # The Optane reports queue/fua 0: its FUA rows are marked as emulated.
        self.assertIn("C2 fua (emul) N=4k", text)
        self.assertIn("(emul): queue/fua was 0", text)

        rep = io.StringIO()
        self.assertEqual(cb.main(["report", str(res), "--max-smr-loss-pct", "5"], rep), 0)
        self.assertIn("VERDICT: without T1, CMR holds only metadata", rep.getvalue())

    def test_missed_log_share_is_invalid(self):
        args, system, devices, plan = self.setup_run("--experiments", "C2,C4", "--log-kib", "64")
        system.driver_hook = FakeDriver(share=0.7)  # 30% target -> 21%, 50% -> 35%
        ex, out = self.execute(args, system, devices, plan)
        self.assertEqual(ex.run(), 0)
        rep = io.StringIO()
        self.assertEqual(cb.main(["report", str(self.root / "res")], rep), 2)
        text = rep.getvalue()
        self.assertRegex(text, r"70/30 .*21\.0/30\s+NO")
        self.assertIn("invalid mixes: 70/30, 50/50", text)
        self.assertIn("VERDICT: inconclusive", text)
        rep = io.StringIO()
        self.assertEqual(cb.main(["report", str(self.root / "res"), "--max-share-error", "20"], rep), 0)

    def test_fua_marked_emulated_when_queue_fua_is_zero(self):
        fx = fixture(**{p: {"fua": 0} for p in HDD[:3]})
        args, system, devices, plan = self.setup_run("--experiments", "C1,C2", "--spans", "1G",
                                                     "--c1-bs", "4k", "--qd", "1", "--log-kib", "4", fx=fx)
        ex, out = self.execute(args, system, devices, plan)
        self.assertEqual(ex.run(), 0)
        meta = json.loads((self.root / "res/runs/c1-wce1-bs4k-qd1-fua1-span1g.meta.json").read_text())
        self.assertEqual(meta["queue"]["hdd0"]["fua"], "0")
        rep = io.StringIO()
        cb.main(["report", str(self.root / "res")], rep)
        text = rep.getvalue()
        self.assertRegex(text, r"on\s+4k\s+1\s+1 \(emul\)\s+1g")
        self.assertRegex(text, r"on\s+4k\s+1\s+0\s+1g")  # fua=0 rows are not marked
        self.assertRegex(text, r"on\s+fua \(emul\)\s+4k")
        self.assertRegex(text, r"on\s+fsync\s+4k")

    def test_failure_restores_wce(self):
        args, system, devices, plan = self.setup_run()
        system.fail_on = "c2-wce0-fsync-n16k"
        ex, out = self.execute(args, system, devices, plan)
        with self.assertRaisesRegex(cb.HarnessError, "c2-wce0-fsync-n16k"):
            ex.run()
        self.assertIn("sdparm --set=WCE=0", " ".join(map(str, sum(system.executed, []))))
        self.assertRestored(system)
        self.assertEqual(system.executed[-1], ["write", "/sys/block/sdd/device/rescan", "1"])
        self.assertIn("WCE restored", out.getvalue())
        meta = json.loads((self.root / "res/runs/c2-wce0-fsync-n16k.meta.json").read_text())
        self.assertIn("exit status", meta["status"])
        rep = io.StringIO()
        self.assertEqual(cb.main(["report", str(self.root / "res")], rep), 0)
        self.assertIn("failed runs: c2-wce0-fsync-n16k", rep.getvalue())
        self.assertRegex(rep.getvalue(), r"wce=off .*inconclusive")
        self.assertIn("rule holds with wce=on)", rep.getvalue())

    def test_signals_restore_wce(self):
        for sig in (signal.SIGTERM, signal.SIGHUP):
            with self.subTest(sig=sig):
                root = self.root / sig.name
                root.mkdir()
                args = parse_run("--results", str(root / "res"), "--lock-file", str(root / "lock"),
                                 "--execute", "--i-understand-this-destroys-data", "--experiments", "C1",
                                 "--spans", "1G", "--wce", "off")
                system = cb.FakeSystem(fixture())
                devices, problems = cb.inspect_all(system, args)
                plan = cb.build_plan(args, devices)

                def hook(argv):
                    os.kill(os.getpid(), sig)
                    return 0
                system.fio_hook = hook
                before = signal.getsignal(sig)
                with self.assertRaises(SystemExit) as e:
                    cb.Executor(system, args, devices, plan, io.StringIO()).run()
                self.assertEqual(e.exception.code, 128 + sig)
                self.assertEqual(system.devices[HDD[0]]["wce"], 1)
                self.assertEqual(self.sdparm_sets(system)[-1][1], "--set=WCE=1")
                self.assertIs(signal.getsignal(sig), before)

    def test_wce_read_back_mismatch(self):
        args, system, devices, plan = self.setup_run("--experiments", "C1", "--spans", "1G",
                                                     fx=fixture(**{HDD[0]: {"wce_sticky": True}}))
        ex, out = self.execute(args, system, devices, plan)
        with self.assertRaisesRegex(cb.HarnessError, "hdd0: WCE reads back 1 after setting 0"):
            ex.run()
        self.assertFalse(system.fio_hook.calls[12:])  # no run in the wce=off state

    def test_stale_kernel_cache_after_set_refuses(self):
        args, system, devices, plan = self.setup_run("--experiments", "C1", "--spans", "1G",
                                                     fx=fixture(**{HDD[0]: {"stale_write_cache": True}}))
        ex, out = self.execute(args, system, devices, plan)
        with self.assertRaisesRegex(cb.HarnessError, "kernel queue/write_cache is 'write back' "
                                                     "after setting WCE=0"):
            ex.run()
        self.assertEqual(len(system.fio_hook.calls), 12)  # all wce=on runs, none with wce=off

    def test_failing_restore_exits_1_with_manual_command(self):
        args, system, devices, plan = self.setup_run("--experiments", "C1", "--spans", "1G",
                                                     "--wce", "off")
        system.fail_on = "--set=WCE=1"
        ex, out = self.execute(args, system, devices, plan)
        self.assertEqual(ex.run(), 1)
        self.assertIn(f"ERROR: could not restore WCE on hdd0; run manually: sdparm --set=WCE=1 {HDD[0]}"
                      " && echo 1 > /sys/block/sdb/device/rescan", out.getvalue())
        wce = json.loads((self.root / "res/wce.json").read_text())
        self.assertEqual(wce["restored"]["hdd0"]["read_back"], 0)

    def test_lock_device_failure_after_wce_recorded(self):
        args, system, devices, plan = self.setup_run(fx=fixture(**{HDD[2]: {"locked": True}}))
        ex, out = self.execute(args, system, devices, plan)
        with self.assertRaisesRegex(cb.HarnessError, "/dev/sdd is locked"):
            ex.run()
        wce = json.loads((self.root / "res/wce.json").read_text())
        self.assertEqual(wce["original"], {"hdd0": 1, "hdd1": 1, "hdd2": 1})
        self.assertEqual(wce["transitions"], [])
        self.assertFalse(system.fio_hook.calls or system.driver_hook.calls)
        self.assertRestored(system)

    def test_device_change_during_run_aborts(self):
        args, system, devices, plan = self.setup_run("--experiments", "C1", "--spans", "1G")
        fio = FakeFio()

        def hook(argv):
            system.links[HDD[0]] = "/dev/sdz"
            return fio(argv)
        system.fio_hook = hook
        ex, out = self.execute(args, system, devices, plan)
        with self.assertRaisesRegex(cb.HarnessError, "now resolves to /dev/sdz"):
            ex.run()
        self.assertEqual(len(fio.calls), 1)
        self.assertIn("could not restore WCE on hdd0", out.getvalue())

    def test_mount_during_run_aborts(self):
        args, system, devices, plan = self.setup_run("--experiments", "C1", "--spans", "1G")

        def hook(argv):
            system.devices[HDD[0]]["mounts"] = [{"target": "/mnt/oops"}]
            return FakeFio()(argv)
        system.fio_hook = hook
        with self.assertRaisesRegex(cb.HarnessError, "mounted at /mnt/oops"):
            self.execute(args, system, devices, plan)[0].run()

    def test_results_directory_must_be_fresh(self):
        args, system, devices, plan = self.setup_run()
        (self.root / "res").mkdir()
        with self.assertRaisesRegex(cb.HarnessError, "exists"):
            self.execute(args, system, devices, plan)[0].run()
        self.assertEqual(system.executed, [])

    def test_exclusive_lock(self):
        args, system, devices, plan = self.setup_run()
        fd = os.open(self.root / "lock", os.O_RDWR | os.O_CREAT)
        self.addCleanup(os.close, fd)
        fcntl.flock(fd, fcntl.LOCK_EX)
        with self.assertRaisesRegex(cb.HarnessError, "another cmr-bench run"):
            self.execute(args, system, devices, plan)[0].run()
        self.assertEqual(system.executed, [])
        self.assertFalse((self.root / "res").exists())

    def test_lock_file_symlink_is_refused(self):
        args, system, devices, plan = self.setup_run()
        (self.root / "target").write_text("")
        os.symlink(self.root / "target", self.root / "lock")
        with self.assertRaisesRegex(cb.HarnessError, "cannot open lock file"):
            self.execute(args, system, devices, plan)[0].run()

    def test_zone_reset_is_verified(self):
        args, system, devices, plan = self.setup_run("--experiments", "C4", "--wce", "on")
        system.reset_zones = lambda fd, sector, count: system.devices[HDD[0]].setdefault(
            "_zone_state", {}).update({NR_ZONES - 1: "4(fu)"})
        with self.assertRaisesRegex(cb.HarnessError, "not empty after reset"):
            self.execute(args, system, devices, plan)[0].run()


class ReportTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.res = Path(self.tmp.name)
        (self.res / "runs").mkdir()
        self.seq = 0

    def add(self, run_id, experiment, params, jobs=None, commit=None, status=0, **meta):
        self.seq += 1
        m = {"run_id": run_id, "seq": self.seq, "experiment": experiment, "params": params,
             "status": status, "queue": {"hdd0": {"fua": "1"}}, **meta}
        (self.res / "runs" / f"{run_id}.meta.json").write_text(json.dumps(m))
        if jobs is not None:
            (self.res / "runs" / f"{run_id}.json").write_text(json.dumps({"jobs": jobs}))
        if commit is not None:
            (self.res / "runs" / f"{run_id}.commit.json").write_text(json.dumps(commit))

    def scenario(self, c2_p99=(12.0, 18.0), log_p99=(15.0, 19.0), baseline=(250e6, 120e6),
                 mixed=((225e6, 220e6), (110e6, 100e6)), shares=((30, 50), (30, 50))):
        for wce, p99, lp99, base, mix, share in zip((1, 0), c2_p99, log_p99, baseline, mixed, shares):
            for mode, extra in (("fsync", 0.0), ("fua", -2.0)):
                self.add(f"c2-wce{wce}-{mode}-n64k", "C2",
                         {"wce": wce, "role": "hdd0", "mode": mode, "commit": 65536},
                         commit=commit_json(100.0, p99 + extra))
            self.add(f"c4-wce{wce}-baseline", "C4", {"wce": wce, "kind": "smr-only", "mix": None,
                                                    "mode": "fsync", "commit": 65536},
                     jobs=[fio_job("smr", write=ddir(base, 200))])
            for (s, c), bw, got in zip(((70, 30), (50, 50)), mix, share):
                self.add(f"c4-wce{wce}-mix{s}-{c}", "C4",
                         {"wce": wce, "kind": "mix", "mix": [s, c], "mode": "fsync", "commit": 65536},
                         jobs=[fio_job("smr", write=ddir(bw, 200))], commit=commit_json(got, lp99),
                         rate=float(c), ref_rate=100.0)

    def report(self, *extra):
        out = io.StringIO()
        rc = cb.main(["report", str(self.res), *extra], out)
        return rc, out.getvalue()

    def test_rule_holds(self):
        self.scenario()
        rc, text = self.report()
        self.assertEqual(rc, 0)
        # wce=on: C2 12 ms, C4 log 15 ms, worst loss 12% -> holds; wce=off: loss 16.7% -> fails.
        self.assertRegex(text, r"wce=on .*C2 p99 12\.00 ms \[pass\].*C4 log p99 15\.00 ms \[pass\]"
                               r".*SMR loss 12\.0% \[pass\].*rule holds")
        self.assertRegex(text, r"wce=off .*SMR loss 16\.7% \[FAIL\].*rule fails")
        self.assertIn("rule holds with wce=on", text)
        self.assertIn("Decision rule (fsync commits of 64k)", text)

    def test_c4_log_latency_under_interference_counts(self):
        self.scenario(log_p99=(25.0, 25.0))
        rc, text = self.report()
        self.assertRegex(text, r"wce=on .*C4 log p99 25\.00 ms \[FAIL\].*rule fails")
        self.assertIn("VERDICT: without T1", text)

    def test_rule_fails_on_c2_latency(self):
        self.scenario(c2_p99=(25.0, 40.0))
        rc, text = self.report()
        self.assertEqual(rc, 0)
        self.assertIn("VERDICT: without T1", text)

    def test_thresholds_are_options(self):
        self.scenario(c2_p99=(25.0, 40.0), log_p99=(25.0, 25.0))
        rc, text = self.report("--max-commit-p99-ms", "30")
        self.assertIn("VERDICT: retain minimal WAL", text)
        rc, text = self.report("--max-commit-p99-ms", "30", "--max-smr-loss-pct", "10")
        self.assertIn("VERDICT: without T1", text)

    def test_fua_is_decisive_only_when_requested(self):
        self.scenario(c2_p99=(21.0, 40.0))  # fsync 21 ms fails; fua is 19 ms
        rc, text = self.report()
        self.assertRegex(text, r"wce=on .*C2 p99 21\.00 ms \[FAIL\]")
        rc, text = self.report("--decision-mode", "fua")
        # The C4 log ran in fsync mode, so its latency cannot satisfy a fua decision.
        self.assertRegex(text, r"wce=on .*C2 p99 19\.00 ms \[pass\].*C4 log p99 - ms \[n/a\]")
        self.assertIn("VERDICT: inconclusive", text)

    def test_missed_share_makes_state_inconclusive(self):
        self.scenario(shares=((30, 43), (30, 50)))  # 50/50 on wce=on reached only 43%
        rc, text = self.report()
        self.assertRegex(text, r"wce=on .*invalid mixes: 50/50  -> inconclusive")
        self.assertEqual(rc, 2)  # wce=off fails on loss, wce=on is undecided
        rc, text = self.report("--max-share-error", "8")
        self.assertIn("rule holds with wce=on", text)

    def test_valid_failure_outweighs_invalid_mix(self):
        self.scenario(shares=((30, 43), (30, 50)), mixed=((200e6, 220e6), (110e6, 100e6)))
        rc, text = self.report()
        self.assertRegex(text, r"wce=on .*SMR loss 20\.0% \[FAIL\].*rule fails")

    def test_missing_data_is_inconclusive(self):
        self.add("c2-wce1-fsync-n64k", "C2", {"wce": 1, "role": "hdd0", "mode": "fsync", "commit": 65536},
                 commit=commit_json(100, 10))
        rc, text = self.report()
        self.assertEqual(rc, 2)
        self.assertIn("VERDICT: inconclusive", text)
        rc, text = self.report("--commit-kib", "16")
        self.assertIn("n/a", text)

    def test_partial_failure_does_not_hide_a_fail(self):
        self.scenario(c2_p99=(25.0, 10.0), mixed=((225e6, 220e6), (115e6, 110e6)))
        rc, text = self.report()
        self.assertIn("rule holds with wce=off", text)
        (self.res / "runs" / "c4-wce0-baseline.json").unlink()
        rc, text = self.report()
        self.assertEqual(rc, 2)
        self.assertIn("VERDICT: inconclusive", text)

    def test_not_a_results_directory(self):
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cb.main(["report", str(self.res / "nope")], io.StringIO()), 1)

    def test_quantile(self):
        self.assertEqual(cb.quantile([1, 2, 3, 4], 50), 2)
        self.assertEqual(cb.quantile(list(range(1, 1001)), 99.9), 999)
        self.assertIsNone(cb.quantile([], 50))
        stats = cb.latency_stats([5, 1, 3])
        self.assertEqual((stats["N"], stats["min"], stats["max"]), (3, 1, 5))


if __name__ == "__main__":
    unittest.main()
