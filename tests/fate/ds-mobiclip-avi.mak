# Intermediate AVI files of the MobiClip Video for Windows codecs: the Nintendo
# DS ones (VXS1, converted by AviToDs.exe to .vx; MODS, converted by
# AviToMobiclipDs.exe to .mods): encode, mux, demux and decode.

DS_MOBICLIP_AVI_SRC = "testsrc2=size=256x192:rate=25:duration=0.4"

FATE_DS_MOBICLIP_AVI-$(call TRANSCODE, VX, AVI, LAVFI_INDEV TESTSRC2_FILTER FORMAT_FILTER VX_DECODER) += fate-avi-vxs1
fate-avi-vxs1: CMD = transcode lavfi "testsrc2=size=256x192:rate=25:duration=0.4,format=rgb24" avi \
    "-c:v vx -quantizer 28" "-c:v rawvideo -pix_fmt rgb24" "-show_entries stream=codec_name,codec_tag_string,width,height,extradata_size"

FATE_DS_MOBICLIP_AVI-$(call TRANSCODE, MOBICLIP, AVI, LAVFI_INDEV TESTSRC2_FILTER MOBICLIP_DECODER) += fate-avi-mods
fate-avi-mods: CMD = transcode lavfi $(DS_MOBICLIP_AVI_SRC) avi \
    "-c:v mobiclip -mobiclip 2 -moflex 0 -qp 30" "-c:v rawvideo -pix_fmt rgb24" "-show_entries stream=codec_name,codec_tag_string,width,height"

# The Wii codec's AVI (VXS2), which MoCoderAvi.exe converts to .mo
FATE_DS_MOBICLIP_AVI-$(call TRANSCODE, MOBICLIP, AVI, LAVFI_INDEV TESTSRC2_FILTER MOBICLIP_DECODER) += fate-avi-vxs2
fate-avi-vxs2: CMD = transcode lavfi $(DS_MOBICLIP_AVI_SRC) avi \
    "-c:v mobiclip -vtag VXS2 -qp 30" "-c:v rawvideo -pix_fmt yuv420p" "-show_entries stream=codec_name,codec_tag_string,width,height"

FATE_FFMPEG += $(FATE_DS_MOBICLIP_AVI-yes)
fate-ds-mobiclip-avi: $(FATE_DS_MOBICLIP_AVI-yes)
