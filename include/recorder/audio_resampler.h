#ifndef GSR_RECORDER_AUDIO_RESAMPLER_H
#define GSR_RECORDER_AUDIO_RESAMPLER_H

#include <stdbool.h>
#include <stdint.h>

#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libswresample/swresample.h>

typedef struct {
    SwrContext *swr;
    AVAudioFifo *fifo;
    uint8_t **converted_samples;
    int converted_samples_capacity;

    enum AVSampleFormat output_sample_format;
    int num_channels;
    int sample_rate;
    int frame_size;

    int64_t num_output_samples;
    double smoothed_excess_samples;
} gsr_audio_resampler;

/* Converts audio to the codec format and outputs it in frames of exactly the codec frame size */
bool gsr_audio_resampler_init(gsr_audio_resampler *self, const AVCodecContext *codec_context, enum AVSampleFormat input_sample_format);
void gsr_audio_resampler_deinit(gsr_audio_resampler *self);

bool gsr_audio_resampler_write(gsr_audio_resampler *self, const void *samples, int num_samples);
bool gsr_audio_resampler_has_frame(const gsr_audio_resampler *self);
bool gsr_audio_resampler_read_frame(gsr_audio_resampler *self, AVFrame *frame);
int64_t gsr_audio_resampler_get_num_output_samples(const gsr_audio_resampler *self);

/*
    Gradually stretches or squeezes the audio to remove |num_excess_samples|, which is how many more samples have been output
    than the time that has passed. Should be called once for every frame of audio received.
*/
void gsr_audio_resampler_compensate_drift(gsr_audio_resampler *self, double num_excess_samples);

#endif /* GSR_RECORDER_AUDIO_RESAMPLER_H */
