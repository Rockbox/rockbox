/*
 * Rockbox virtual platform (RBVP): the codec. Playback volume is applied in
 * software, as with the dummy codec, and the radio has its own volume.
 */
#ifndef __RBVP_CODEC_H__
#define __RBVP_CODEC_H__

#define RBVP_VOLUME_MIN     RBVP_RADIO_VOLUME_MUTE
#define RBVP_VOLUME_MAX     0
AUDIOHW_SETTING(VOLUME, "dB", 0, 1, -74, 0, 0)

#endif /* __RBVP_CODEC_H__ */
