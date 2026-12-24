"""Makes small discs for the tests: a DVD with episodes, a Blu-ray with two clips, an audio CD, and damaged and locked ones."""
import json, os, random, struct, subprocess, sys

def run(*command, **more):
    result = subprocess.run([str(c) for c in command], capture_output=True, **more)
    if result.returncode: sys.exit(" ".join(map(str, command)) + "\n" + result.stderr.decode(errors="replace")[-2000:])
    return result.stdout

def ffmpeg(*command): return run("ffmpeg", "-y", "-loglevel", "error", *command)

def picture(seconds, number, size="720x576", rate=25):
    return ["-f", "lavfi", "-i", f"testsrc2=s={size}:r={rate}:d={seconds},hue=h={number * 60}"]

def tone(seconds, pitch): return ["-f", "lavfi", "-i", f"sine=f={pitch}:r=48000:d={seconds}"]

def u8(*v): return bytes(v)
def u16(v): return struct.pack(">H", v)
def u32(v): return struct.pack(">I", v)

# DVD: three episodes, the first of two files, so that the clock of the disc starts anew inside of it.
def dvd(folder):
    os.makedirs(folder, exist_ok=True)
    parts = [("a", 7, 1), ("b", 5, 2), ("c", 12, 3), ("d", 11, 4)]
    for name, seconds, number in parts:
        ffmpeg(*picture(seconds, number), *tone(seconds, 300 + 100 * number), *tone(seconds, 1000 + 100 * number), "-map", "0:v", "-map", "1:a", "-map", "2:a",
               "-target", "pal-dvd", "-aspect", "16:9", "-b:v", "2500k", "-g", "12", "-c:a:0", "ac3", "-b:a:0", "192k", "-c:a:1", "pcm_dvd", "-ar", "48000", "-ac", "2", f"{folder}/{name}.plain.mpg")
        from_png = f"{folder}/{name}.png"
        ffmpeg("-f", "lavfi", "-i", "color=black@0:s=720x576,format=rgba,drawbox=x=200:y=470:w=320:h=40:color=white:t=fill:replace=1", "-frames:v", "1", from_png)
        xml = f"{folder}/{name}.xml"
        open(xml, "w").write(f'<subpictures><stream><spu start="00:00:01.00" end="00:00:03.00" image="{from_png}" transparent="000000" xoffset="0" yoffset="0"/>'
                             f'<spu start="00:00:03.50" end="00:00:04.50" image="{from_png}" transparent="000000"/></stream></subpictures>')
        with open(f"{folder}/{name}.plain.mpg", "rb") as source, open(f"{folder}/{name}.mpg", "wb") as target:
            subprocess.run(["spumux", xml], stdin=source, stdout=target, stderr=subprocess.DEVNULL, check=True, env={**os.environ, "VIDEO_FORMAT": "PAL"})
    vob = lambda n, chapters: f'<vob file="{folder}/{n}.mpg" chapters="{chapters}"/>'
    open(f"{folder}/dvd.xml", "w").write(
        f'<dvdauthor dest="{folder}/tree"><vmgm/><titleset><titles><video format="pal" aspect="16:9" widescreen="nopanscan"/>'
        '<audio format="ac3" lang="tr"/><audio format="pcm" lang="en"/><subpicture lang="tr"/>'
        f'<pgc>{vob("a", "0,3")}{vob("b", "0")}</pgc><pgc>{vob("c", "0,6")}</pgc><pgc>{vob("d", "0")}</pgc></titles></titleset></dvdauthor>')
    run("dvdauthor", "-x", f"{folder}/dvd.xml", env={**os.environ, "VIDEO_FORMAT": "PAL"})
    run("genisoimage", "-quiet", "-dvd-video", "-udf", "-V", "KAYIP_ADA_S02", "-o", f"{folder}/dvd.iso", f"{folder}/tree")

def lock_dvd(source, target):
    """Set the flag for scrambled content, as on a disc with CSS."""
    data = bytearray(open(source, "rb").read())
    for at in range(0, len(data), 2048):
        if data[at:at + 4] == b"\0\0\1\xba" and data[at + 14:at + 17] == b"\0\0\1" and data[at + 17] in (0xe0, 0xbd): data[at + 20] |= 0x10
    open(target, "wb").write(data)

# Blu-ray

def pgs(seconds):
    """A white bar as a subtitle, twice."""
    def segment(moment, kind, body): return b"PG" + u32(int(moment * 90000)) + u32(0) + u8(kind) + u16(len(body)) + body
    out, number = b"", 0
    for start, stop in ((1, 2.5), (3, 4)):
        line = b"".join(b"\0" + u8(0xc0 | 400 >> 8, 400 & 255, 1) + b"\0\0" for _ in range(30))
        window = u8(1, 0) + u16(700) + u16(900) + u16(400) + u16(30)
        out += segment(start, 0x16, u16(1920) + u16(1080) + u8(0x10) + u16(number) + u8(0x80, 0, 0, 1) + u16(0) + u8(0, 0) + u16(700) + u16(900))
        out += segment(start, 0x17, window) + segment(start, 0x14, u8(0, 0, 1, 235, 128, 128, 255))
        out += segment(start, 0x15, u16(0) + u8(0, 0xc0) + (len(line) + 4).to_bytes(3, "big") + u16(400) + u16(30) + line) + segment(start, 0x80, b"")
        out += segment(stop, 0x16, u16(1920) + u16(1080) + u8(0x10) + u16(number + 1) + u8(0, 0, 0, 0)) + segment(stop, 0x17, window) + segment(stop, 0x80, b"")
        number += 2
    return out

def attributes(kind):
    body = {"video": u8(0x1b, 0x61, 0x30, 0, 0), "sound": u8(0x81, 0x31) + b"tur", "sound2": u8(0x80, 0x31) + b"eng", "words": u8(0x90) + b"tur" + u8(0)}[kind]
    return u8(len(body)) + body

STREAMS = [(0x1011, "video"), (0x1100, "sound"), (0x1101, "sound2"), (0x1200, "words")]

def clip(folder, tree, name, seconds, number, start):
    sup = f"{folder}/{name}.sup"
    open(sup, "wb").write(pgs(seconds))
    path = f"{tree}/BDMV/STREAM/{name}.m2ts"
    ffmpeg(*picture(seconds, number, "1920x1080"), *tone(seconds, 200 + 100 * number), *tone(seconds, 900 + 100 * number), "-i", sup, "-map", "0:v", "-map", "1:a", "-map", "2:a", "-map", "3:s",
           "-c:v", "libx264", "-preset", "ultrafast", "-crf", "30", "-g", "25", "-bf", "2", "-c:a:0", "ac3", "-ac:a:0", "2", "-c:a:1", "pcm_bluray", "-ac:a:1", "2", "-sample_fmt:a:1", "s16", "-c:s", "copy",
           "-output_ts_offset", start, "-f", "mpegts", "-mpegts_m2ts_mode", "1", path)
    # The size of a clip is a multiple of 32 packets.
    data = open(path, "rb").read()
    count = -(-len(data) // 6144) * 32
    data += (b"\0\0\0\0\x47\x1f\xff\x10" + b"\xff" * 184) * (count - len(data) // 192)
    open(path, "wb").write(data)
    packets = json.loads(run("ffprobe", "-loglevel", "error", "-select_streams", "v", "-show_packets", "-of", "json", path))["packets"]
    keys = [(int(p["pts"]), int(p["pos"]) // 192) for p in packets if "K" in p["flags"]]
    first, last = keys[0][0], max(int(p["pts"]) for p in packets) + 3600
    sequence = u8(0, 1) + u32(0) + u8(1, 0) + u16(0x1001) + u32(0) + u32(first // 2) + u32(last // 2)
    program = u8(0, 1) + u32(0) + u16(0x100) + u8(len(STREAMS), 0) + b"".join(u16(pid) + attributes(kind) for pid, kind in STREAMS)
    coarse, fine, before = [], [], None
    for i, (pts, spn) in enumerate(keys):
        high = (pts >> 19 & 0x3fff, spn & ~0x1ffff)
        if high != before: coarse.append((i, pts >> 19 & 0x3fff, spn)); before = high
        fine.append(1 << 28 | (pts >> 9 & 0x7ff) << 17 | spn & 0x1ffff)
    table = u32(4 + 8 * len(coarse)) + b"".join(((i << 14 | p) << 32 | s).to_bytes(8, "big") for i, p, s in coarse) + b"".join(u32(f) for f in fine)
    head = (0x1011 << 80 | 1 << 66 | len(coarse) << 50 | len(fine) << 32 | 14).to_bytes(12, "big")
    points = u16(1) + u8(0, 1) + head + table
    facts = u16(0) + u8(1, 1) + u32(0) + u32(6000000) + u32(count) + bytes(128) + u16(30) + u8(0x80) + b"HDMV" + bytes(25)
    parts, blocks = b"", []
    for block in (facts, sequence, program, points, b""):
        blocks.append(40 + len(parts))
        parts += u32(len(block)) + block
    info = b"HDMV0200" + b"".join(u32(b) for b in blocks[1:]) + u32(0) + bytes(12) + parts
    open(f"{tree}/BDMV/CLIPINF/{name}.clpi", "wb").write(info)
    return name, first, last

def playlist(tree, number, clips, marks):
    items = b""
    for i, (name, first, last) in enumerate(clips):
        table = u16(0) + u8(1, 2, 1, 0, 0, 0, 0) + bytes(5) + b"".join(u8(9, 1) + u16(pid) + bytes(6) + attributes(kind) for pid, kind in STREAMS)
        body = name.encode() + b"M2TS" + u16(1) + u8(0) + u32(first // 2) + u32(last // 2) + bytes(8) + u8(0, 0) + u16(0) + u16(len(table)) + table
        items += u16(len(body)) + body
    listing = u16(0) + u16(len(clips)) + u16(0) + items
    marking = u16(len(marks)) + b"".join(u8(0, 1) + u16(item) + u32((clips[item][1] + int(at * 90000)) // 2) + u16(0xffff) + u32(0) for item, at in marks)
    general = u8(0, 1) + u16(0) + bytes(8) + u16(0)
    at = 40 + 4 + len(general)
    open(f"{tree}/BDMV/PLAYLIST/{number:05d}.mpls", "wb").write(
        b"MPLS0200" + u32(at) + u32(at + 4 + len(listing)) + u32(0) + bytes(20) + u32(len(general)) + general + u32(len(listing)) + listing + u32(len(marking)) + marking)

def bluray(folder):
    tree = f"{folder}/tree"
    for name in ("STREAM", "CLIPINF", "PLAYLIST", "AUXDATA", "BDJO", "JAR", "META"): os.makedirs(f"{tree}/BDMV/{name}", exist_ok=True)
    os.makedirs(f"{tree}/CERTIFICATE", exist_ok=True)
    # Both clips begin at nearly the same time stamp, as on real discs.
    clips = [clip(folder, tree, "00001", 6, 1, 600), clip(folder, tree, "00002", 5, 3, 600)]
    playlist(tree, 1, clips, [(0, 0), (0, 4), (1, 0)])
    index = u8(0x40, 0, 0, 0, 0, 0, 0, 0) + bytes(4)
    body = index * 2 + u16(1) + index
    app = bytes(34)
    open(f"{tree}/BDMV/index.bdmv", "wb").write(b"INDX0200" + u32(40 + 4 + len(app)) + u32(0) + bytes(24) + u32(len(app)) + app + u32(len(body)) + body)
    run("genisoimage", "-quiet", "-udf", "-allow-limited-size", "-iso-level", "3", "-V", "YAZ_TATILI", "-o", f"{folder}/bluray.iso", tree)

def lock_bluray(folder):
    os.makedirs(f"{folder}/tree/AACS", exist_ok=True)
    open(f"{folder}/tree/AACS/Unit_Key_RO.inf", "wb").write(bytes(2048))
    run("genisoimage", "-quiet", "-udf", "-iso-level", "3", "-V", "KILITLI", "-o", f"{folder}/locked.iso", f"{folder}/tree")

def audio(folder):
    os.makedirs(folder, exist_ok=True)
    data = b""
    places = []
    for i, seconds in enumerate((4, 5, 3)):
        places.append(len(data) // 2352)
        data += ffmpeg("-f", "lavfi", "-i", f"aevalsrc=sin({300 + 200 * i}*2*PI*t)/3|sin({500 + 200 * i}*2*PI*t)/4:s=44100:d={seconds}", "-f", "s16le", "-")
    open(f"{folder}/cd.bin", "wb").write(data)
    cue = 'PERFORMER "Deneme Grubu"\nTITLE "Yol Albümü"\nFILE "cd.bin" BINARY\n'
    for i, at in enumerate(places):
        cue += f'  TRACK {i + 1:02d} AUDIO\n    TITLE "Parça {i + 1}"\n    INDEX 01 {at // 4500:02d}:{at // 75 % 60:02d}:{at % 75:02d}\n'
    open(f"{folder}/cd.cue", "w", encoding="latin-1").write(cue) # As CD-Text is.
    return places

def files(folder):
    os.makedirs(f"{folder}/tree", exist_ok=True)
    ffmpeg(*picture(3, 5, "320x240"), "-c:v", "libx264", f"{folder}/tree/Tatil.mp4")
    run("genisoimage", "-quiet", "-J", "-r", "-V", "DOSYALAR", "-o", f"{folder}/files.iso", f"{folder}/tree")
