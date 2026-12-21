#!/usr/bin/env python3
"""Run the S1.5/S2 suite locally and optionally replay a copied hardware archive."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HC = ROOT / "benchmarks/hc620"


def run(*args, **kw):
    subprocess.run(list(map(str,args)), check=True, cwd=ROOT, **kw)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin",type=Path,help="directory containing the test, CLI and benchmark binaries")
    parser.add_argument("--hardware",type=Path,help="offline batch directory")
    parser.add_argument("--output",type=Path,required=True,help="new output directory")
    args = parser.parse_args()
    out = args.output.resolve()
    binary = args.bin.resolve(strict=True)
    out.mkdir()
    py = sys.executable
    for script in ("check_core.py","check_layers.py"):
        run(py,ROOT/"scripts"/script)
    for suite in (HC,ROOT/"benchmarks/cmr"):
        run(py,"-m","unittest","discover","-s",suite)
    with (out/"cpp.log").open("x") as log:
        run(binary/"shora_tests",stdout=log,stderr=subprocess.STDOUT)
    run(py,ROOT/"tests/integration/native-rebuild-file.py",binary/"shora")
    with (out/"model.json").open("x") as f:
        run(py,HC/"fullscale.py",stdout=f)
    with tempfile.TemporaryDirectory() as tmp, (out/"files.csv").open("x") as f:
        run(binary/"shora_file_cache",Path(tmp)/"scratch",stdout=f)
    sys.path.insert(0,str(HC))
    import batchreport
    with (out/"file-summary.json").open("x") as f:
        json.dump(batchreport.files(out/"files.csv","synthetic"),f,indent=2,allow_nan=False)
    if args.hardware:
        result = batchreport.report(args.hardware.resolve(strict=True))
        with (out/"hardware.json").open("x") as f:
            json.dump(result,f,indent=2,allow_nan=False)
    print("Validated results in",out)


if __name__ == "__main__":
    main()
