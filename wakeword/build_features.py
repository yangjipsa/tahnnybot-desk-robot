"""Augment generated clips and write microWakeWord feature sets (adapted from basic_training_notebook.ipynb).

    python build_features.py <clip_dir> <out_features_dir>
"""
import os
import sys

from mmap_ninja.ragged import RaggedMmap

from microwakeword.audio.augmentation import Augmentation
from microwakeword.audio.clips import Clips
from microwakeword.audio.spectrograms import SpectrogramGeneration

clip_dir, out_root = sys.argv[1], sys.argv[2]

clips = Clips(
    input_directory=clip_dir,
    file_pattern="*.wav",
    max_clip_duration_s=None,
    remove_silence=False,
    random_split_seed=10,
    split_count=0.1,
)
augmenter = Augmentation(
    augmentation_duration_s=2.0,  # training keeps only the last 1.5 s; 3.2 s x 10 slides filled the disk
    augmentation_probabilities={
        "SevenBandParametricEQ": 0.1,
        "TanhDistortion": 0.1,
        "PitchShift": 0.1,
        "BandStopFilter": 0.1,
        "AddColorNoise": 0.1,
        "AddBackgroundNoise": 0.75,
        "Gain": 1.0,
        "RIR": 0.5,
    },
    impulse_paths=["mit_rirs"],
    background_paths=["fma_16k", "audioset_16k"],
    background_min_snr_db=-5,
    background_max_snr_db=10,
    min_jitter_s=0.195,
    max_jitter_s=0.205,
)

for split, split_name, repetition, slide in (
    ("training", "train", 1, 5),  # slide_frames simulates streaming inference while training non-streaming
    ("validation", "validation", 1, 5),
    ("testing", "test", 1, 1),  # the test set runs the streaming model
):
    out_dir = os.path.join(out_root, split)
    os.makedirs(out_dir, exist_ok=True)
    spectrograms = SpectrogramGeneration(clips=clips, augmenter=augmenter, slide_frames=slide, step_ms=10)
    RaggedMmap.from_generator(
        out_dir=os.path.join(out_dir, "wakeword_mmap"),
        sample_generator=spectrograms.spectrogram_generator(split=split_name, repeat=repetition),
        batch_size=100,
        verbose=True,
    )
print("done", out_root)
