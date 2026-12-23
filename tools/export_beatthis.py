#!/usr/bin/env python3
"""Converts the "small0" checkpoint of Beat This! to res/analyzer/beatthis-small.bin

Beat This! is published under the MIT license by CPJKU, Institute of
Computational Perception, JKU Linz: https://github.com/CPJKU/beat_this

Usage: export_beatthis.py small0.ckpt res/analyzer/beatthis-small.bin

The file starts with "BTH1", followed by all tensors as 16 bit floats in the order
in which src/analyzer/beatthis.cpp reads them. Matrices are stored with one row
per input, batch normalizations are merged into the convolutions before them.
"""

import sys

import numpy as np
import torch

EPS = 1e-5  # of torch.nn.BatchNorm


def main():
    checkpoint = torch.load(sys.argv[1], map_location="cpu", weights_only=True)
    w = {
        k.removeprefix("model.").replace("_orig_mod.", ""): v.double().numpy()
        for k, v in checkpoint["state_dict"].items()
    }
    out = []

    def linear(name, bias):
        out.append(w[name + ".weight"].T)
        if bias:
            out.append(w[name + ".bias"])

    def attention(name):
        out.append(w[name + ".norm.gamma"])
        linear(name + ".to_qkv", False)
        linear(name + ".to_gates", True)
        linear(name + ".to_out.0", False)

    def feed_forward(name):
        out.append(w[name + ".net.0.gamma"])
        linear(name + ".net.1", True)
        linear(name + ".net.4", True)

    def convolution(name, norm):
        weight = w[name + ".weight"]  # out, in, frequency, time
        scale = w[norm + ".weight"] / np.sqrt(w[norm + ".running_var"] + EPS)
        weight = weight * scale[:, None, None, None]
        # one row per (frequency, time, in)
        out.append(weight.transpose(2, 3, 1, 0).reshape(-1, len(scale)))
        out.append(w[norm + ".bias"] - w[norm + ".running_mean"] * scale)

    stem = "frontend.stem."
    scale = w[stem + "bn1d.weight"] / np.sqrt(w[stem + "bn1d.running_var"] + EPS)
    out.append(scale)
    out.append(w[stem + "bn1d.bias"] - w[stem + "bn1d.running_mean"] * scale)
    convolution(stem + "conv2d", stem + "bn2d")
    for i in range(3):
        block = f"frontend.blocks.{i}."
        attention(block + "partial.attnF")
        feed_forward(block + "partial.ffF")
        attention(block + "partial.attnT")
        feed_forward(block + "partial.ffT")
        convolution(block + "conv2d", block + "norm")
    # Inputs are ordered (channel, frequency), the C++ code has (frequency, channel)
    weight = w["frontend.linear.weight"]
    weight = weight.reshape(weight.shape[0], -1, 4).transpose(0, 2, 1)
    out.append(weight.reshape(weight.shape[0], -1).T)
    out.append(w["frontend.linear.bias"])
    for i in range(6):
        attention(f"transformer_blocks.layers.{i}.0")
        feed_forward(f"transformer_blocks.layers.{i}.1")
    out.append(w["transformer_blocks.norm.gamma"])
    linear("task_heads.beat_downbeat_lin", True)

    data = np.concatenate([x.ravel() for x in out])
    assert np.abs(data).max() < 65504
    with open(sys.argv[2], "wb") as f:
        f.write(b"BTH1")
        f.write(data.astype("<f2").tobytes())
    print(len(data), "values")


main()
