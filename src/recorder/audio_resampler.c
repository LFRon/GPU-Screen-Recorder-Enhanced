#include "../../include/recorder/audio_resampler.h"
#include "../../include/log.h"

#include <string.h>
#include <math.h>

#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>

#define RESAMPLER_FILTER_SIZE 16
#define DRIFT_SMOOTHING_SECONDS 1.0
#define DRIFT_CORRECTION_SECONDS 10.0
#define DRIFT_MAX_SPEED_CHANGE 0.005

static SwrContext* create_swr(const AVCodecContext *codec_context, enum AVSampleFormat input_sample_format) {
    SwrContext *swr = swr_alloc();
    if(!swr)
        return NULL;

    #if LIBAVUTIL_VERSION_MAJOR <= 56
    av_opt_set_channel_layout(swr, "in_channel_layout", AV_CH_LAYOUT_STEREO, 0);
    av_opt_set_channel_layout(swr, "out_channel_layout", AV_CH_LAYOUT_STEREO, 0);
    #elif LIBAVUTIL_VERSION_MAJOR >= 59
    av_opt_set_chlayout(swr, "in_chlayout", &codec_context->ch_layout, 0);
    av_opt_set_chlayout(swr, "out_chlayout", &codec_context->ch_layout, 0);
    #else
    av_opt_set_chlayout(swr, "in_channel_layout", &codec_context->ch_layout, 0);
    av_opt_set_chlayout(swr, "out_channel_layout", &codec_context->ch_layout, 0);
    #endif
    av_opt_set_int(swr, "in_sample_rate", codec_context->sample_rate, 0);
    av_opt_set_int(swr, "out_sample_rate", codec_context->sample_rate, 0);
    av_opt_set_sample_fmt(swr, "in_sample_fmt", input_sample_format, 0);
    av_opt_set_sample_fmt(swr, "out_sample_fmt", codec_context->sample_fmt, 0);
    av_opt_set_int(swr, "flags", SWR_FLAG_RESAMPLE, 0);
    av_opt_set_int(swr, "filter_size", RESAMPLER_FILTER_SIZE, 0);

    if(swr_init(swr) < 0) {
        swr_free(&swr);
        return NULL;
    }

    return swr;
}

static void free_converted_samples(gsr_audio_resampler *self) {
    if(self->converted_samples) {
        av_freep(&self->converted_samples[0]);
        av_freep(&self->converted_samples);
    }
    self->converted_samples_capacity = 0;
}

static bool ensure_converted_samples_capacity(gsr_audio_resampler *self, int num_samples) {
    if(num_samples <= self->converted_samples_capacity)
        return true;

    free_converted_samples(self);
    if(av_samples_alloc_array_and_samples(&self->converted_samples, NULL, self->num_channels, num_samples, self->output_sample_format, 0) < 0)
        return false;

    self->converted_samples_capacity = num_samples;
    return true;
}

bool gsr_audio_resampler_init(gsr_audio_resampler *self, const AVCodecContext *codec_context, enum AVSampleFormat input_sample_format) {
    memset(self, 0, sizeof(*self));
    self->output_sample_format = codec_context->sample_fmt;
#if LIBAVCODEC_VERSION_MAJOR < 60
    self->num_channels = codec_context->channels;
#else
    self->num_channels = codec_context->ch_layout.nb_channels;
#endif
    self->sample_rate = codec_context->sample_rate;
    self->frame_size = codec_context->frame_size;

    self->swr = create_swr(codec_context, input_sample_format);
    if(!self->swr) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "gsr_audio_resampler_init: failed to create SwrContext");
        gsr_audio_resampler_deinit(self);
        return false;
    }

    self->fifo = av_audio_fifo_alloc(self->output_sample_format, self->num_channels, self->frame_size * 2);
    if(!self->fifo) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "gsr_audio_resampler_init: failed to create audio fifo");
        gsr_audio_resampler_deinit(self);
        return false;
    }

    return true;
}

void gsr_audio_resampler_deinit(gsr_audio_resampler *self) {
    free_converted_samples(self);

    if(self->fifo) {
        av_audio_fifo_free(self->fifo);
        self->fifo = NULL;
    }

    if(self->swr)
        swr_free(&self->swr);
}

bool gsr_audio_resampler_write(gsr_audio_resampler *self, const void *samples, int num_samples) {
    const int max_output_samples = swr_get_out_samples(self->swr, num_samples);
    if(max_output_samples < 0 || !ensure_converted_samples_capacity(self, max_output_samples)) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "gsr_audio_resampler_write: failed to allocate buffer for converted audio");
        return false;
    }

    const uint8_t *input_samples = samples;
    const int num_output_samples = swr_convert(self->swr, self->converted_samples, max_output_samples, &input_samples, num_samples);
    if(num_output_samples < 0) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "gsr_audio_resampler_write: failed to convert audio");
        return false;
    }

    if(av_audio_fifo_write(self->fifo, (void**)self->converted_samples, num_output_samples) < num_output_samples) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "gsr_audio_resampler_write: failed to write audio to fifo");
        return false;
    }

    self->num_output_samples += num_output_samples;
    return true;
}

bool gsr_audio_resampler_has_frame(const gsr_audio_resampler *self) {
    return av_audio_fifo_size(self->fifo) >= self->frame_size;
}

bool gsr_audio_resampler_read_frame(gsr_audio_resampler *self, AVFrame *frame) {
    if(!gsr_audio_resampler_has_frame(self))
        return false;
    return av_audio_fifo_read(self->fifo, (void**)frame->extended_data, self->frame_size) == self->frame_size;
}

int64_t gsr_audio_resampler_get_num_output_samples(const gsr_audio_resampler *self) {
    return self->num_output_samples;
}

void gsr_audio_resampler_compensate_drift(gsr_audio_resampler *self, double num_excess_samples) {
    const double frame_duration_seconds = (double)self->frame_size / (double)self->sample_rate;
    const double smoothing_factor = frame_duration_seconds / DRIFT_SMOOTHING_SECONDS;
    self->smoothed_excess_samples += (num_excess_samples - self->smoothed_excess_samples) * smoothing_factor;

    const int compensation_distance = self->sample_rate * DRIFT_CORRECTION_SECONDS;
    const double max_sample_delta = compensation_distance * DRIFT_MAX_SPEED_CHANGE;
    const double sample_delta = fmax(-max_sample_delta, fmin(-self->smoothed_excess_samples, max_sample_delta));
    swr_set_compensation(self->swr, (int)llround(sample_delta), compensation_distance);
}
