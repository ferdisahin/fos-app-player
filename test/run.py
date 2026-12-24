#!/usr/bin/env python3
"""Tests of the engine with discs that are made here. usage: run.py SOURCE_FOLDER [FOLDER_FOR_DISCS]"""
import hashlib, json, os, subprocess, sys, tempfile
sys.path.insert(0, os.path.join(sys.argv[1], "test"))
import discs

app = os.path.join(sys.argv[1], "app")
work = sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp()
os.environ["FOS_TEST_SHORT"] = "1"
home = tempfile.mkdtemp()
faults = 0

def check(name, good, detail=""):
    global faults
    faults += not good
    print(("ok    " if good else "FAIL  ") + name + ("" if good else f"  {detail}"), flush=True)

def forget():
    """The locked discs look like the open ones from outside."""
    if os.path.exists(f"{home}/disc"): os.unlink(f"{home}/disc")

def engine(source, *order, out=None, path="-", stdout=None):
    """The disc is descriptor 3 and the file is 4, as in FOS TV."""
    disc = os.open(source, os.O_RDONLY)
    target = os.open(out, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644) if out else os.open("/dev/null", os.O_RDWR)
    high = (os.dup2(disc, 50), os.dup2(target, 51))
    def place(): os.dup2(50, 3); os.dup2(51, 4)
    result = subprocess.run([app, *map(str, order), path], stdout=stdout or subprocess.PIPE, stderr=subprocess.PIPE, preexec_fn=place, close_fds=False, cwd=home, timeout=120)
    for fd in (disc, target, *high): os.close(fd)
    if result.stderr: print(result.stderr.decode(errors="replace")[-1500:])
    return result

def packets(path, stream):
    data = json.loads(discs.run("ffprobe", "-loglevel", "error", "-select_streams", stream, "-show_packets", "-of", "json", path))["packets"]
    return [(float(p.get("pts_time", -1)), int(p["size"]), "K" in p["flags"]) for p in data]

def frames(path, stream, *more):
    """What the pictures or the sound look like after decoding."""
    return [line.split(",")[-1].strip() for line in discs.run("ffmpeg", "-loglevel", "error", *more, "-i", path, "-map", f"0:{stream}", "-f", "framemd5", "-").decode().splitlines() if line[0] != "#"]

def sound(path, stream, *more): return discs.run("ffmpeg", "-loglevel", "error", *more, "-i", path, "-map", f"0:{stream}", "-f", "s16le", "-")

def facts(path): return json.loads(discs.run("ffprobe", "-loglevel", "error", "-show_streams", "-show_format", "-show_chapters", "-of", "json", path))

def even(times, step):
    # The clock of a DVD is rounded where a new one begins.
    times = sorted(times)
    return all(abs(b - a - step) < 0.01 for a, b in zip(times, times[1:]))

def test_dvd():
    folder = f"{work}/dvd"
    discs.dvd(folder)
    iso, out = f"{folder}/dvd.iso", f"{folder}/out.mkv"
    disc = json.loads(engine(iso, "probe").stdout)
    check("dvd: kind and label", disc["kind"] == "dvd" and disc["label"] == "KAYIP_ADA_S02" and not disc["protected"], disc)
    check("dvd: three episodes", disc["series"] and [t["seconds"] for t in disc["titles"]] == [12, 12, 11] or [round(t["seconds"]) for t in disc["titles"]] == [11, 11, 10], disc)
    check("dvd: tracks", disc["titles"][0]["sounds"] == ["tur", "eng"] and disc["titles"][0]["subtitles"] == ["tur"] and disc["titles"][0]["chapters"] == 3, disc["titles"][0])
    result = engine(iso, "copy", 1, "Kayıp Ada 1", out=out)
    check("dvd: copy", result.stdout.endswith(b"OK\n"), result.stdout)
    info = facts(out)
    check("dvd: streams", [s["codec_name"] for s in info["streams"]] == ["mpeg2video", "ac3", "pcm_s16le", "dvd_subtitle"], [s["codec_name"] for s in info["streams"]])
    check("dvd: languages", [s["tags"].get("language") for s in info["streams"]][1:] == ["tur", "eng", "tur"], [s["tags"] for s in info["streams"]])
    check("dvd: aspect", info["streams"][0]["display_aspect_ratio"] == "16:9", info["streams"][0].get("display_aspect_ratio"))
    starts = [float(c["start_time"]) for c in info["chapters"]]
    check("dvd: chapters", len(starts) == 3 and abs(starts[1] - 3) < 0.6 and abs(starts[2] - 7) < 0.3, starts)
    check("dvd: name", info["format"]["tags"]["title"] == "Kayıp Ada 1")
    video = packets(out, "v:0")
    check("dvd: every picture, evenly, over a new clock", len(video) == 300 and even([p[0] for p in video], 0.04), (len(video), [t for t in zip(sorted(p[0] for p in video), sorted(p[0] for p in video)[1:]) if abs(t[1] - t[0] - 0.04) > 0.003]))
    check("dvd: pictures are the same", frames(out, "v:0") == frames(f"{folder}/a.mpg", "v:0") + frames(f"{folder}/b.mpg", "v:0"))
    first, second = packets(f"{folder}/a.mpg", "a:0"), packets(f"{folder}/b.mpg", "a:0")
    voice = packets(out, "a:0")
    check("dvd: sound is complete", abs(len(voice) - len(first) - len(second)) <= 2, (len(voice), len(first), len(second)))
    begin = packets(f"{folder}/a.mpg", "v:0")[0][0]
    check("dvd: sound is in time", abs((voice[0][0] - video[0][0]) - (first[0][0] - begin)) < 0.04, (voice[0], video[0], first[0], begin))
    check("dvd: subtitles are in time", len(packets(out, "s:0")) == 4 and abs(packets(out, "s:0")[0][0] - 1) < 0.2 and abs(packets(out, "s:0")[2][0] - 8) < 0.2, packets(out, "s:0"))
    plain = sound(out, "a:1")
    check("dvd: PCM is the same", plain[2000:800000] in sound(f"{folder}/a.mpg", "a:1") or sound(f"{folder}/a.mpg", "a:1")[20000:800000] in plain)
    for moment in (0, 5000, 9000):
        with open(f"{folder}/play.mkv", "wb") as stream: engine(iso, "play", 1, moment, out=f"{folder}/note", stdout=stream)
        begun = float(open(f"{folder}/note").read().split()[1])
        shown = packets(f"{folder}/play.mkv", "v:0")
        check(f"dvd: play from {moment} ms", 0 <= moment / 1000 - begun < 1.1 and abs(len(shown) - (12 - begun) * 25) <= 2 and shown[0][2] and shown[0][0] < 0.15, (begun, len(shown), shown[:2]))
    result = engine(iso, "image", out=f"{folder}/copy.iso")
    same = hashlib.sha256(open(iso, "rb").read()).digest() == hashlib.sha256(open(f"{folder}/copy.iso", "rb").read()).digest()
    check("dvd: image is the same", result.stdout.endswith(b"OK\n") and same)
    # The open disc was in the drive just before, and the locked one looks the same from outside.
    discs.lock_dvd(iso, f"{folder}/locked.iso")
    engine(iso, "probe")
    with open(f"{folder}/play.mkv", "wb") as stream: engine(f"{folder}/locked.iso", "play", 1, 0, out=f"{folder}/note", stdout=stream)
    check("dvd: a locked disc does not play either", "protected" in open(f"{folder}/note").read(), open(f"{folder}/note").read())
    for order in (("copy", 1, "x"), ("image",)):
        engine(iso, "probe")
        result = engine(f"{folder}/locked.iso", *order, out=out)
        check(f"dvd: no {order[0]} of a locked disc after an open one", result.stdout == b"E protected\n" and os.path.getsize(out) == 0, result.stdout)
    engine(iso, "probe")
    check("dvd: a locked disc is named", json.loads(engine(f"{folder}/locked.iso", "probe").stdout)["protected"] == "css")
    for order in (("copy", 1, "x"), ("image",)):
        result = engine(f"{folder}/locked.iso", *order, out=out)
        check(f"dvd: no {order[0]} of a locked disc", result.stdout == b"E protected\n" and os.path.getsize(out) == 0, result.stdout)
    forget()
    data = open(iso, "rb").read()
    open(f"{folder}/short.iso", "wb").write(data[:len(data) * 3 // 4])
    result = engine(f"{folder}/short.iso", "copy", 3, "x", out=out)
    check("dvd: a damaged disc is no good copy", result.stdout.splitlines()[-1] == b"E damaged", result.stdout)

def test_bluray():
    folder = f"{work}/bluray"
    discs.bluray(folder)
    iso, out = f"{folder}/bluray.iso", f"{folder}/out.mkv"
    disc = json.loads(engine(iso, "probe").stdout)
    check("bluray: kind and label", disc["kind"] == "bluray" and disc["label"] == "YAZ_TATILI" and not disc["protected"] and not disc.get("series"), disc)
    check("bluray: tracks", disc.get("titles") and disc["titles"][0]["sounds"] == ["tur", "eng"] and disc["titles"][0]["subtitles"] == ["tur"] and disc["titles"][0]["chapters"] == 3, disc)
    result = engine(iso, "copy", 1, "Yaz Tatili", out=out)
    check("bluray: copy", result.stdout.endswith(b"OK\n"), result.stdout)
    info = facts(out)
    check("bluray: streams", [s["codec_name"] for s in info["streams"]][:2] == ["h264", "ac3"] and info["streams"][3]["codec_name"] == "hdmv_pgs_subtitle", [s["codec_name"] for s in info["streams"]])
    check("bluray: languages", [s["tags"].get("language") for s in info["streams"]][1:] == ["tur", "eng", "tur"])
    starts = [float(c["start_time"]) for c in info["chapters"]]
    check("bluray: chapters", len(starts) == 3 and abs(starts[1] - 4) < 0.1 and abs(starts[2] - 6) < 0.1, starts)
    video = packets(out, "v:0")
    check("bluray: every picture, evenly, over two clips", len(video) == 275 and even([p[0] for p in video], 0.04), (len(video), sorted(p[0] for p in video)[:4]))
    stream = f"{folder}/tree/BDMV/STREAM"
    check("bluray: pictures are the same", frames(out, "v:0") == frames(f"{stream}/00001.m2ts", "v:0") + frames(f"{stream}/00002.m2ts", "v:0"))
    words = packets(out, "s:0")
    early = packets(f"{stream}/00001.m2ts", "s:0")[0][0] - min(p[0] for p in packets(f"{stream}/00001.m2ts", "v:0"))
    check("bluray: subtitles are whole and in time", len(words) == 8 and all(abs(words[i][0] - first - i // 4 * 6) < 0.05 for i, first in ((0, early), (4, early))), (early, words))
    plain, whole = sound(out, "a:1"), sound(f"{stream}/00001.m2ts", "a:1")
    check("bluray: PCM is the same", whole[20000:800000] in plain)
    for moment in (0, 4500, 8300):
        with open(f"{folder}/play.mkv", "wb") as target: engine(iso, "play", 1, moment, out=f"{folder}/note", stdout=target)
        begun = float(open(f"{folder}/note").read().split()[1])
        shown = packets(f"{folder}/play.mkv", "v:0")
        check(f"bluray: play from {moment} ms", 0 <= moment / 1000 - begun < 1.6 and abs(len(shown) - (11 - begun) * 25) <= 3 and shown[0][2], (begun, len(shown), shown[:2]))
    discs.lock_bluray(folder)
    check("bluray: a locked disc is named", json.loads(engine(f"{folder}/locked.iso", "probe").stdout)["protected"] == "aacs")
    result = engine(f"{folder}/locked.iso", "copy", 1, "x", out=out)
    check("bluray: no copy of a locked disc", result.stdout == b"E protected\n" and os.path.getsize(out) == 0, result.stdout)

def test_audio():
    folder = f"{work}/audio"
    places = discs.audio(folder)
    cue, out = f"{folder}/cd.cue", f"{folder}/out.flac"
    disc = json.loads(engine(cue, "probe", path=cue).stdout)
    check("audio: kind, names", disc["kind"] == "audio" and disc["label"] == "Deneme Grubu - Yol Albümü" and [t["name"] for t in disc["titles"]] == ["Parça 1", "Parça 2", "Parça 3"], disc)
    check("audio: lengths", [t["seconds"] for t in disc["titles"]] == [4, 5, 3], disc)
    result = engine(cue, "copy", 2, "Parça 2", out=out, path=cue)
    data = open(f"{folder}/cd.bin", "rb").read()[places[1] * 2352:places[2] * 2352]
    check("audio: copy is the same", result.stdout.endswith(b"OK\n") and sound(out, "a:0") == data, result.stdout)
    with open(f"{folder}/play.mkv", "wb") as stream: engine(cue, "play", 2, 2000, out=f"{folder}/note", path=cue, stdout=stream)
    check("audio: play from 2 s", sound(f"{folder}/play.mkv", "a:0") == data[2 * 44100 * 4:], len(sound(f"{folder}/play.mkv", "a:0")))

def test_other():
    folder = f"{work}/files"
    discs.files(folder)
    disc = json.loads(engine(f"{folder}/files.iso", "probe").stdout)
    check("files: a disc with files", disc["kind"] == "data" and disc["label"] == "DOSYALAR", disc)
    open(f"{folder}/noise.iso", "wb").write(os.urandom(3 << 20))
    check("files: noise is no disc", json.loads(engine(f"{folder}/noise.iso", "probe").stdout)["kind"] == "none")
    if os.path.exists("/dev/full"):
        disc, target = os.open(f"{folder}/files.iso", os.O_RDONLY), os.open("/dev/full", os.O_RDWR)
        high = os.dup2(disc, 50), os.dup2(target, 51)
        result = subprocess.run([app, "image", "-"], stdout=subprocess.PIPE, preexec_fn=lambda: (os.dup2(50, 3), os.dup2(51, 4)), close_fds=False, cwd=home)
        check("files: a full disk is told", result.stdout.splitlines()[-1:] == [b"E full"], result.stdout)

wanted = os.environ.get("ONLY", "dvd bluray audio other").split()
for name in wanted: globals()["test_" + name]()
print("PLAYER_TEST " + ("FAIL %d" % faults if faults else "PASS"))
sys.exit(bool(faults))
