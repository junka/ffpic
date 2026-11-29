"""Datasets: random patches for training, whole pictures for evaluation."""

from __future__ import annotations

from pathlib import Path

import numpy as np
import torch
from PIL import Image
from torch.utils.data import Dataset

EXTS = {".png", ".jpg", ".jpeg", ".webp", ".bmp", ".ppm", ".tif", ".tiff"}


def list_images(root):
    files = sorted(p for p in Path(root).rglob("*") if p.suffix.lower() in EXTS)
    if not files:
        raise FileNotFoundError("no images under %s" % root)
    return files


def to_tensor(img):
    a = np.asarray(img, dtype=np.uint8)
    return torch.from_numpy(a.copy()).permute(2, 0, 1).float() / 255


class PatchDataset(Dataset):
    """Random patch x patch crops with a random horizontal flip."""

    def __init__(self, root, patch=256):
        self.files = list_images(root)
        self.patch = patch

    def __len__(self):
        return len(self.files)

    def __getitem__(self, i):
        img = Image.open(self.files[i]).convert("RGB")
        w, h = img.size
        p = self.patch
        if min(w, h) < p:
            s = p / min(w, h)
            img = img.resize((max(p, round(w * s)), max(p, round(h * s))), Image.BICUBIC)
            w, h = img.size
        x0 = int(torch.randint(0, w - p + 1, ()))
        y0 = int(torch.randint(0, h - p + 1, ()))
        img = img.crop((x0, y0, x0 + p, y0 + p))
        if torch.rand(()) < 0.5:
            img = img.transpose(Image.FLIP_LEFT_RIGHT)
        return to_tensor(img)


class FullImageDataset(Dataset):
    def __init__(self, root):
        self.files = list_images(root)

    def __len__(self):
        return len(self.files)

    def __getitem__(self, i):
        return to_tensor(Image.open(self.files[i]).convert("RGB"))
