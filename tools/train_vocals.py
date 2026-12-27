#!/usr/bin/env python3
"""Trains the vocal detector of src/analyzer/vocaldetector.cpp

It learns from a source separation: each training file is a .npz archive with
    mel    log mel spectrogram of the track, as computed by LogMelSpect of
           beat_this (50 frames per second, 128 bands)
    vocal  level of the separated vocals in dB, one value per frame
    level  level of the whole track in dB, one value per frame
The vocals of res/analyzer/vocals.bin were separated with the "2stems" model of
Spleeter (Deezer, MIT license) from about 120 tracks of many styles.

Usage: train_vocals.py folder res/analyzer/vocals.bin

The file starts with "VOC1", followed by all weights as 32 bit floats in the
order in which vocaldetector.cpp reads them. Matrices are stored with one row per
input, batch normalizations are merged into the layers before them.
"""

import glob
import sys

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

FRAMES_PER_VALUE = 10
CHUNK_VALUES = 30
BATCH = 16
EPOCHS = 8
CHANNELS = (16, 24, 32, 48)
POOLS = ((2, 1), (2, 5), (2, 2), (4, 1))  # bands, frames
LAST_BANDS = 4
HIDDEN = 48


def load(folder):
    tracks = []
    for path in sorted(glob.glob(folder + "/*.npz")):
        data = np.load(path)
        count = len(data["mel"]) // FRAMES_PER_VALUE
        frames = count * FRAMES_PER_VALUE
        power = 10 ** (data["vocal"][:frames].astype("f4") / 10)
        power = power.reshape(count, FRAMES_PER_VALUE).mean(1)
        level = 10 * np.log10(power + 1e-9) - np.percentile(data["level"], 90)
        # 20 dB below the track is nothing, 12 dB below is clearly heard
        vocals = np.clip((level + 20) / 8, 0, 1).astype("f4")
        tracks.append((data["mel"][:frames].astype("f4"), vocals))
    return tracks


class Net(nn.Module):
    def __init__(self):
        super().__init__()
        self.register_buffer("mean", torch.zeros(128))
        self.register_buffer("deviation", torch.ones(128))
        sizes = (1,) + CHANNELS
        self.convolutions = nn.ModuleList(
            nn.Conv2d(a, b, 3, padding=1, bias=False)
            for a, b in zip(sizes, sizes[1:])
        )
        self.norms = nn.ModuleList(nn.BatchNorm2d(size) for size in CHANNELS)
        self.hidden = nn.Conv1d(CHANNELS[-1] * LAST_BANDS, HIDDEN, 5, padding=2)
        self.hidden_norm = nn.BatchNorm1d(HIDDEN)
        self.output = nn.Conv1d(HIDDEN, 1, 5, padding=2)
        self.dropout = nn.Dropout(0.2)

    def forward(self, x):  # (batch, frame, band)
        x = ((x - self.mean) / self.deviation).transpose(1, 2)[:, None]
        for conv, norm, pool in zip(self.convolutions, self.norms, POOLS):
            x = F.max_pool2d(F.relu(norm(conv(x))), pool)
        x = self.dropout(x.flatten(1, 2))
        x = self.dropout(F.relu(self.hidden_norm(self.hidden(x))))
        return self.output(x)[:, 0]


def augment(x, rng):
    """Other volume and pitch, some bands missing"""
    x = x + rng.uniform(-0.7, 0.5)
    shift = rng.randint(-4, 5)
    if shift:
        x = np.roll(x, shift, 1)
        if shift > 0:
            x[:, :shift] = x[:, shift : shift + 1]
        else:
            x[:, shift:] = x[:, shift - 1 : shift]
    band = rng.randint(0, 120)
    x[:, band : band + rng.randint(0, 12)] = x.mean()
    return x


def train(tracks):
    rng = np.random.RandomState(0)
    torch.manual_seed(0)
    net = Net()
    sample = np.concatenate([mel[::50] for mel, _ in tracks])
    net.mean[:] = torch.tensor(sample.mean(0))
    net.deviation[:] = torch.tensor(sample.std(0) + 0.1)
    chunks = [
        (i, start)
        for i, (_, vocals) in enumerate(tracks)
        for start in range(0, len(vocals) - CHUNK_VALUES, CHUNK_VALUES)
    ]
    batches = len(chunks) // BATCH
    optimizer = torch.optim.AdamW(net.parameters(), 3e-3, weight_decay=1e-2)
    scheduler = torch.optim.lr_scheduler.OneCycleLR(
        optimizer, 4e-3, total_steps=batches * EPOCHS + 1
    )
    for epoch in range(EPOCHS):
        rng.shuffle(chunks)
        total = 0
        for batch in range(batches):
            inputs = []
            targets = []
            for i, start in chunks[batch * BATCH : (batch + 1) * BATCH]:
                mel, vocals = tracks[i]
                start += rng.randint(-15, 16)
                start = min(max(0, start), len(vocals) - CHUNK_VALUES)
                end = start + CHUNK_VALUES
                part = mel[start * FRAMES_PER_VALUE : end * FRAMES_PER_VALUE]
                inputs.append(augment(part, rng))
                targets.append(vocals[start:end])
            loss = F.binary_cross_entropy_with_logits(
                net(torch.tensor(np.stack(inputs))),
                torch.tensor(np.stack(targets)),
            )
            optimizer.zero_grad()
            loss.backward()
            optimizer.step()
            scheduler.step()
            total += loss.item()
        print(epoch, total / batches, flush=True)
    return net.eval()


def export(net, path):
    out = [1 / net.deviation, -net.mean / net.deviation]
    for conv, norm in zip(net.convolutions, net.norms):
        scale = norm.weight / torch.sqrt(norm.running_var + norm.eps)
        weight = conv.weight * scale[:, None, None, None]
        # one row per (band, frame, channel)
        out.append(weight.permute(2, 3, 1, 0))
        out.append(norm.bias - norm.running_mean * scale)
    norm = net.hidden_norm
    scale = norm.weight / torch.sqrt(norm.running_var + norm.eps)
    weight = net.hidden.weight * scale[:, None, None]
    weight = weight.reshape(HIDDEN, CHANNELS[-1], LAST_BANDS, -1)
    # one row per (frame, band, channel)
    out.append(weight.permute(3, 2, 1, 0))
    out.append(net.hidden.bias * scale + norm.bias - norm.running_mean * scale)
    out.append(net.output.weight.permute(2, 1, 0))
    out.append(net.output.bias)
    with open(path, "wb") as file:
        file.write(b"VOC1")
        for values in out:
            values = values.detach().reshape(-1).numpy()
            file.write(values.astype("<f4").tobytes())


if __name__ == "__main__":
    export(train(load(sys.argv[1])), sys.argv[2])
