"""Download + convert augmentation audio for microWakeWord (MIT RIR, FMA xsmall, one AudioSet shard) to 16 kHz WAV."""
import io, json, os, subprocess, zipfile, urllib.request
import numpy as np, soundfile as sf, pyarrow.parquet as pq
from scipy.signal import resample_poly
from math import gcd

HF = "https://huggingface.co/datasets"
def get(url, path):
    if not os.path.exists(path):
        subprocess.run(["curl", "-sSL", "-C", "-", "--retry", "5", "-o", path, url], check=True)

def to16k(a, sr):
    if a.ndim > 1: a = a.mean(axis=1)
    if sr != 16000:
        g = gcd(sr, 16000); a = resample_poly(a, 16000 // g, sr // g)
    return (np.clip(a, -1, 1) * 32767).astype(np.int16)

# 1) MIT RIR (already 16 kHz wav)
os.makedirs("mit_rirs", exist_ok=True)
tree = json.load(urllib.request.urlopen(f"https://huggingface.co/api/datasets/davidscripka/MIT_environmental_impulse_responses/tree/main/16khz"))
for x in tree:
    get(f"{HF}/davidscripka/MIT_environmental_impulse_responses/resolve/main/{x['path']}", os.path.join("mit_rirs", os.path.basename(x["path"])))
print("rir", len(os.listdir("mit_rirs")), flush=True)

# 2) FMA xsmall mp3 -> fma_16k
os.makedirs("fma", exist_ok=True); os.makedirs("fma_16k", exist_ok=True)
get(f"{HF}/mchl914/fma_xsmall/resolve/main/fma_xs.zip", "fma/fma_xs.zip")
n = 0
with zipfile.ZipFile("fma/fma_xs.zip") as z:
    for name in z.namelist():
        if not name.endswith(".mp3"): continue
        out = os.path.join("fma_16k", os.path.basename(name).replace(".mp3", ".wav"))
        if os.path.exists(out): n += 1; continue
        try:
            a, sr = sf.read(io.BytesIO(z.read(name)), dtype="float32")
            sf.write(out, to16k(a, sr), 16000, subtype="PCM_16"); n += 1
        except Exception as e:
            print("skip", name, e)
os.remove("fma/fma_xs.zip")
print("fma", n, flush=True)

# 3) AudioSet balanced shard 09 (parquet with flac bytes) -> audioset_16k
os.makedirs("audioset", exist_ok=True); os.makedirs("audioset_16k", exist_ok=True)
get(f"{HF}/agkphysics/AudioSet/resolve/main/data/bal_train/09.parquet", "audioset/09.parquet")
t = pq.read_table("audioset/09.parquet")
col = t.column("audio").to_pylist()
n = 0
for i, row in enumerate(col):
    try:
        a, sr = sf.read(io.BytesIO(row["bytes"]), dtype="float32")
        sf.write(os.path.join("audioset_16k", f"as09_{i:05d}.wav"), to16k(a, sr), 16000, subtype="PCM_16"); n += 1
    except Exception as e:
        pass
os.remove("audioset/09.parquet")
print("audioset", n, flush=True)
