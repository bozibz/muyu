# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Export the trained digits classifier as a standard two-layer ML Program."""
import json
from pathlib import Path
import sys

import numpy as np

from make_digits import classifier, K
from make_program import export


def main(source, out):
    w, b, v, c, cases = classifier(source)
    layers = [(np.array(matrix, dtype=np.float32), np.array(bias, dtype=np.float32))
              for matrix, bias in ((w, b), (v, c))]
    out.mkdir(parents=True, exist_ok=False)
    export(out, K, layers)
    (out / "digits.json").write_text(json.dumps(cases))


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
