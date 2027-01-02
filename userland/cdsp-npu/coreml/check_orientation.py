# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify all four samples, row padding and class probabilities."""
import sys
from pathlib import Path

import numpy as np

from check_sequence_stem import stem_reference, espresso_reference
from check_sequence_encoder import encoder_reference


def check(mil, weights, images, positions, result):
    inputs = np.fromfile(images, "<f2").reshape(4, 32, -1)
    rows = inputs.shape[2] // 4
    if not positions.exists():
        out = np.fromfile(result, "<f2").reshape(4, (inputs.shape[2]+3)//4, 192)
        for i, image in enumerate(inputs):
            np.testing.assert_array_equal(out[i, :rows], espresso_reference(mil, weights, image)[0])
        np.testing.assert_array_equal(out[:, rows:].view("<u2"), 0)
        print(f"exact={4*rows*192} batch=4 width={inputs.shape[2]} padding=zero")
        return
    out = np.fromfile(result, "<f2").reshape(4, rows, -1)
    for i, image in enumerate(inputs):
        stem = stem_reference(mil, weights, image)
        expected = encoder_reference(mil, weights, stem, positions)
        classes = expected.shape[1]
        assert out.shape[2] == ((classes+31)//32)*32
        np.testing.assert_array_equal(out[i, :, classes:].view("<u2"), 0)
        actual = out[i, :, :classes]
        assert np.isfinite(actual).all() and np.all(actual >= 0)
        np.testing.assert_allclose(actual.sum(-1, dtype=np.float64), 1, rtol=0, atol=0.0005)
        np.testing.assert_array_equal(actual, expected)
    print(f"exact={4*rows*classes} batch=4 width={inputs.shape[2]} padding=zero")


if __name__ == "__main__":
    check(*map(Path, sys.argv[1:]))
