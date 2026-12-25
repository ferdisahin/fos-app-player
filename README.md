# Player

Plays DVDs, Blu-ray discs, audio CDs and disc images (ISO) on FOS TV, and copies discs that are not protected.

- Connect a USB drive and insert a disc. FOS TV asks: *Play*, *Copy* or *Cancel*. While a film is playing it only shows a message, and the disc waits in the app.
- An ISO file opens from the *Files* page.
- **Copy as film or series:** each title becomes an MKV file with the picture, all sounds, subtitles and chapters as they are on the disc. Nothing is compressed again. PCM sound is only written in another order of bytes, because MKV has no place for the order of discs.
- **Copy an audio CD:** each track becomes a FLAC file without loss, with the names from CD-Text when the disc has them.
- **Copy the whole disc:** an ISO file, byte for byte.
- Copies go to the device, a USB drive or a network folder (SMB), and films and series appear in the library. The page shows the progress and the time left. Copying goes on in the background and can be cancelled at any time; the unfinished file is removed.

An app for [FOS TV](https://github.com/ferdisahin/fos-tv) 0.9.17 or later. [How apps work](https://github.com/ferdisahin/fos-tv/blob/main/docs/apps.md).

## Protected discs

Most films on DVD and Blu-ray that are sold are protected (CSS, AACS, BD+). **Player does not remove any protection.** It has no keys, and does not use or look for libdvdcss, libaacs or similar libraries. It recognises such a disc, says so, and neither plays nor copies it. That leaves discs without protection, such as your own recordings and discs of publishers that do without it.

## Limits

- Menus of discs are not shown. The titles are in a list instead.
- 3D, the second picture of Blu-ray discs (picture in picture) and Java menus are left out.
- An audio CD is read by libcdio, without the error correction of a special ripping program.
- FAT32 drives cannot hold files of 4 GB or more. Player says so before it starts.

## What was tested

With discs made by the tests: a DVD with three episodes, an interlaced DVD, a Blu-ray disc with two clips and Blu-ray subtitles, an audio CD, a data disc, and locked, damaged and unreadable ones. The tests compare the decoded pictures and sound of the copy with the source. On a Raspberry Pi 4 the interlaced DVD and a Blu-ray disc with 24 Mbit/s played without a lost picture, from image files.

**Not tested yet:** a real USB drive, discs from a shop, Dolby TrueHD and DTS-HD from a Blu-ray disc, Ultra HD, and discs of full size.

## Build

It needs Docker on a machine with arm64.

```
docker build --platform linux/arm64 -t fos-player-build .
docker run --rm -v "$PWD:/a" -w /a fos-player-build make app test
```

FFmpeg and libbluray come with FOS TV. libdvdread and libcdio are linked into the program; their sources are attached to each release. FOS TV needs the GStreamer plugin `deinterlace` for interlaced discs.

## How it works

FOS TV starts the program as a user without rights and hands over the disc as descriptor 3, open for reading only. The program never writes to a path.

| Command | |
| --- | --- |
| `app probe PATH` | What is on the disc, as JSON |
| `app play NUMBER MS PATH` | A title from a moment on, as Matroska on the standard output. The real start is written to descriptor 4 |
| `app copy NUMBER NAME PATH` | A title into the file with descriptor 4 |
| `app image PATH` | The whole disc into the file with descriptor 4 |

While it copies, it prints `P 0.1234`, and at the end `OK` or `E damaged`, `E protected`, `E full` or `E failed`.

## Another kind of medium

A medium is a `Backend` (`backend.h`) with three parts:

- `probe` says whether it knows the disc and fills in the titles, tracks, chapters and the protection.
- `open` gives a `Reader` for one title from a moment on.
- The `Reader` returns the bytes of an MPEG programme stream, a transport stream or raw sound, together with marks that say where they belong on the timeline.

Everything after that (choosing streams, writing MKV and FLAC, jumping, progress) is shared. Add the backend to the list in `main.c` and the file to the `Makefile`.

| File | |
| --- | --- |
| `main.c` | The commands, the list of backends, films and series |
| `dvd.c`, `dvd_input.c` | DVD with libdvdread, which gets a way of reading without libdvdcss |
| `bluray.c` | Blu-ray with libbluray and libudfread |
| `audio.c` | Audio CD with libcdio |
| `remux.c` | From the bytes of a disc to MKV or FLAC with FFmpeg |
| `source.c` | Reads the disc or image, and tries again after a fault |
| `test/` | Makes discs and checks everything above |

## Licence

GPL-3.0, because libdvdread (GPL-2.0 or later) and libcdio (GPL-3.0 or later) are part of the program. DVD and Blu-ray are trademarks of their owners, who have nothing to do with this project.
