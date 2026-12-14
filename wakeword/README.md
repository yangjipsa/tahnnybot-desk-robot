# "Tahnny" wake word (microWakeWord) — training recipe

Output: `firmware/main/tahnny.tflite` (streaming int8, 62 KB). Work folder: `~/mww` (any folder; not part of this
repository). Needs about 40 GB of free disk space while training (negative sets ~9 GB zipped, features ~31 GB).
The model file is for non-commercial use only, because of the augmentation audio licences (see `THIRD_PARTY.md`).
Spelling `tonnie` = the pronunciation we picked ("Tonnie", close to the Korean name Tahn-i). Synthetic voices only.
`generate_samples.py` comes from piper-sample-generator; `build_features.py`, `make_config.py` and
`prep_augment_data.py` are in this folder.

## Environment (`~/mww/env`, conda python 3.10)
- microWakeWord (kahrendt, Apache-2.0) clone, `pip install -e`; torch/torchaudio **2.11** (2.14 torchaudio segfaults),
  tensorflow 2.21, conda-forge scipy (pip scipy failed to load on macOS 27), `datasets<4` (4+ needs torchcodec),
  `pymicro-features==2.0.2` (1.0 renamed `process_samples`), `tensorboard` (training dies at the first summary without it).
- Duplicate OpenMP: torch + sklearn `libomp.dylib` symlinked to `env/lib/libomp.dylib` (originals kept as `.orig`).
- piper-sample-generator (mps-support branch) + `en_US-libritts_r-medium.pt`; patched `torch.load(..., weights_only=False)`.

## Data
- Positives: `generate_samples.py tonnie --max-samples 30000 --batch-size 200 --output-dir pos_tonnie`
- Hard negatives (1500 each): tony tommy donnie honey money johnny bonnie connie funny penny tiny tunnel tawny downy
  -> `neg_similar_all`
- Negative feature sets from HF `kahrendt/microwakeword`: speech, dinner_party, no_speech, dinner_party_eval
- Augmentation audio (`prep_augment_data.py`): MIT RIR, FMA xsmall, one AudioSet shard. **Non-commercial licenses.**

## Steps
```
env/bin/python build_features.py pos_tonnie features_tonnie        # ~10 min, 4.0 GB
env/bin/python build_features.py neg_similar_all features_similar  # 2.8 GB
env/bin/python make_config.py                                      # training_parameters.yaml
env/bin/python -m microwakeword.model_train_eval --training_config='training_parameters.yaml' --train 1 \
  --restore_checkpoint 1 --test_tf_nonstreaming 0 --test_tflite_nonstreaming 0 --test_tflite_nonstreaming_quantized 0 \
  --test_tflite_streaming 0 --test_tflite_streaming_quantized 1 --use_weights "best_weights" mixednet \
  --pointwise_filters "64,64,64,64" --repeat_in_block "1, 1, 1, 1" --mixconv_kernel_sizes '[5], [7,11], [9,15], [23]' \
  --residual_connection "0,0,0,0" --first_conv_filters 32 --first_conv_kernel_size 5 --stride 3
```
- Features: 2.0 s clips, 5 slides. The notebook's 3.2 s x 10 slides x 30k clips was ~40 GB and filled the disk.
- 10k steps on the M-series Mac CPU: ~50 min.
- Result (streaming int8, window 5): cutoff 0.71 -> 17% misses, 0 false accepts/h; 0.58 -> 12.8%, 0.19/h.
  See `tahnny_streaming_roc.txt`. Firmware uses cutoff 0.70.

## Firmware side (`main/wakeword.cpp`)
- esp-tflite-micro + esphome/esp-micro-speech-features (Apache-2.0 frontend lib; ESPHome's GPL C++ was not used).
- Frontend: 30 ms / 10 ms, 40 ch, 125-7500 Hz, PCAN on. Verified on the Mac: C frontend == training features (max diff 0).
- Input quantization: `q = round(v * 0.0390625 / scale) + zero_point` (v = uint16 frontend output).
