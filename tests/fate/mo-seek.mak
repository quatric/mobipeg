# Seeking in MobiClip .mo files: the output starts on the requested frame,
# decoded from the keyframe before it.

FATE_MO_SEEK-$(call TRANSCODE, MOBICLIP, MO, LAVFI_INDEV TESTSRC2_FILTER) += fate-mo-seek
fate-mo-seek: CMD = transcode lavfi "testsrc2=size=160x128:rate=25:duration=2" mobiclip_mo \
    "-c:v mobiclip -g 10 -qp 30" "-frames:v 5" "" "" "-ss 1.3"

FATE_FFMPEG += $(FATE_MO_SEEK-yes)
fate-mo-seek-all: $(FATE_MO_SEEK-yes)
