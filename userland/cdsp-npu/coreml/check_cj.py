# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Reference for one reviewed Chinese/Japanese Espresso recognition line."""
import json
import sys
from pathlib import Path

import numpy as np

from check_sequence_stem import espresso_reference


def half(x):
    return x.astype("<f2").astype(np.float64)


def reference(net, blob, image):
    layers = json.loads(net.read_text())["layers"]
    data = blob.read_bytes()
    n = int.from_bytes(data[:8], "little")
    table = np.frombuffer(data, "<u8", 2*n, 8).reshape(-1, 2)
    pos = 8 + 16*n
    records = {}
    for index, size in table.tolist():
        records[index] = data[pos:pos+size]
        pos += size
    assert pos == len(data)

    def fp(i):
        return np.frombuffer(records[i], "<f4")

    def recurrent(x, layer, reverse):
        suffix = "_reverse" if reverse else ""
        weights = layer["weights"]
        wx, wh, b = (half(fp(weights[k + suffix])) for k in ("W_x", "W_h", "b"))
        inputs = half(x @ wx.reshape(512, -1).T + b)
        hidden = np.zeros(128)
        cell = np.zeros(128)
        result = np.zeros((len(x), 128))
        for t in range(len(x))[::-1 if reverse else 1]:
            gates = inputs[t] + half(wh.reshape(512, -1) @ hidden)
            i, f, o = 1 / (1 + np.exp(-gates[:384].reshape(3, -1)))
            cell = np.clip(f * cell + i * np.tanh(gates[384:]), -500, 500)
            hidden = half(o * np.tanh(cell))
            result[t] = hidden
        return result

    x = espresso_reference(net, blob, np.fromfile(image, "<f2")).reshape(-1, 192).astype(np.float64)
    for layer in (layers[20], layers[25]):
        x = half(recurrent(x, layer, False) + recurrent(x, layer, True))
    coarse, fine = layers[30:]
    w = coarse["weights"]
    q = np.frombuffer(records[w["W_U8"]], "u1").reshape(-1, 128)
    matrix = half((q.astype(np.float32) - 128) * fp(w["per_ch_qscale"])[:, None])
    scores = half(x @ matrix.T + half(fp(coarse["blob_biases"])))
    groups = {}
    for key, idx in fine["weights"].items():
        group, size, field = key.split("/")
        if field == "W":
            prefix = f"{group}/{size}/"
            indices = np.frombuffer(records[fine["weights"][prefix + "scatter_index"]], "<u4")
            groups[int(group)] = (half(fp(idx)).reshape(-1, 128),
                                  half(fp(fine["weights"][prefix + "b"])), indices)
    for row, values in zip(x, scores):
        selected = np.argsort(-values, kind="stable")[:fine["argmax_tree_n_clusters_keep"]]
        a, b, labels = (np.concatenate(parts) for parts in zip(*(groups[g] for g in selected)))
        logits = half(a @ row + b)
        order = np.lexsort((labels, -logits))[:20]
        yield labels[order], logits[order]


def check(net, blob, image, result, codes=None, expected=None):
    rows = np.fromfile(result, dtype=[("labels", "<u4", 20), ("scores", "<f4", 20)])
    assert len(rows) == image.stat().st_size // 256 and len(rows)
    for row, (labels, scores) in zip(rows, reference(net, blob, image), strict=True):
        assert np.isfinite(row["scores"]).all()
        np.testing.assert_array_equal(row["labels"], labels)
        np.testing.assert_array_equal(row["scores"], scores)
    print(f"rows={len(rows)} exact ranked pairs={len(rows)*20}")
    if codes:
        alphabet = [chr(int(x)) for x in codes.read_text().splitlines()]
        labels = rows["labels"][:, 0]
        text = "".join(alphabet[k] for i, k in enumerate(labels)
                       if alphabet[k] != "\ufffe" and (not i or k != labels[i-1]))
        print(text)
        if expected is not None:
            assert text == expected


if __name__ == "__main__":
    check(*map(Path, sys.argv[1:6]), *sys.argv[6:])
