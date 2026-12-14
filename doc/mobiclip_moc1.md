# MOC1: encrypted early MobiClip clips

The 15 small `.mo` demos that Actimagine served from `actimagine.com/Mobiclip/` (Flute,
Poker, Snake, Quizz, Thinker, Tubbie, MangaStyle and others, found on the Wayback Machine) are
MOC1. They are not a bitstream we are missing; they are encrypted.

## What the files show

* `"MOC1"`, a `u32le` payload size that equals the file size minus 8 in every file, then the
  payload. There is no header after that: no sizes, no frame table.
* The payload has an entropy of 7.94 to 7.999 bits per byte, and no standard decompressor
  (zlib, raw deflate, bzip2, LZMA) or single-byte XOR gives anything.
* The first 128 bytes of the payload are the same in every file of a group, and the three
  groups differ from each other (6, 4 and 5 files). Past byte 128 files of one group
  diverge. 128 bytes is the size of an RSA-1024 block, so this is most likely a wrapped
  key per author or licence, followed by the encrypted clip. This is an inference from the
  files, not confirmed.

## What the tools say

The Windows tools in the old Mobiclip installers (`Mobiclip.msi`, `Mobiclip-Pro Edition`,
`Mobiclip-2.72.msi`, also from the Wayback Machine) handle MOC1 in their encoder, `MoCoder`,
whose strings include `MoCoder-PublicCert.pea`, `MoCoder-PrivateKey.pem`, `Invalid Author
Key`, `Encryption failed` and `ClipImei`, and the players refuse a clip with `Clip not
licensed for zone %d` or an expired evaluation licence. So a MOC1 clip is encrypted with an
author key and licensed per zone and, for phones, per device.

## Status

Without the key material nothing can be demuxed, and the keys are not in the archive, so
the `moc1` demuxer only recognises the format and stops with a message. MOC2/MOC3 (the same
site's later Em-Flash clips) are not encrypted and are read by `moc3`.
