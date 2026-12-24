# Seeking in MobiClip .mo files: the output starts on the requested frame,
# decoded from the keyframe before it.

FATE_MO_SEEK-$(call TRANSCODE, MOBICLIP, MO, LAVFI_INDEV TESTSRC2_FILTER) += fate-mo-seek
fate-mo-seek: CMD = transcode lavfi "testsrc2=size=160x128:rate=25:duration=2" mobiclip_mo \
    "-c:v mobiclip -g 10 -qp 30" "-frames:v 5" "" "" "-ss 1.3"

FATE_FFMPEG += $(FATE_MO_SEEK-yes)
fate-mo-seek-all: $(FATE_MO_SEEK-yes)

# The Wii's IMA ADPCM, muxed and decoded with the official decoder's arithmetic
FATE_MO_AUDIO-$(call TRANSCODE, MOBICLIP, MO, LAVFI_INDEV TESTSRC2_FILTER SINE_FILTER ARESAMPLE_FILTER ADPCM_IMA_MOBICLIP_WII_DECODER) += fate-mo-ima-audio
fate-mo-ima-audio: CMD = transcode lavfi "testsrc2=size=48x32:rate=25:duration=1[out0];sine=r=32000:duration=1[out1]" \
    mobiclip_mo "-c:v mobiclip -qp 30" "-map 0:a -af aresample,aformat=sample_fmts=s16"

FATE_FFMPEG += $(FATE_MO_AUDIO-yes)
