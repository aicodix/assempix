/*
Decoder for COFDMTV

Copyright 2021 Ahmet Inan <inan@aicodix.de>
*/

#pragma once

#include <cmath>
#include <iostream>
#include <cstring>
#include <algorithm>

namespace DSP { using std::abs; using std::min; using std::cos; using std::sin; }

#include "frequency_sync.hh"
#include "bip_buffer.hh"
#include "theil_sen.hh"
#include "xorshift.hh"
#include "decibel.hh"
#include "complex.hh"
#include "hilbert.hh"
#include "blockdc.hh"
#include "filter.hh"
#include "window.hh"
#include "coeffs.hh"
#include "bitman.hh"
#include "phasor.hh"
#include "const.hh"
#include "image.hh"
#include "polar.hh"
#include "fft.hh"
#include "mls.hh"
#include "crc.hh"
#include "osd.hh"
#include "psk.hh"

#define STATUS_OKAY 0
#define STATUS_FAIL 1
#define STATUS_SYNC 2
#define STATUS_DONE 3
#define STATUS_HEAP 4
#define STATUS_NOPE 5

struct Interface {
	virtual int process(uint32_t *, uint32_t *, uint32_t *, uint32_t *, const int16_t *, int, int) = 0;

	virtual void cached(float *, int32_t *, int8_t *) = 0;

	virtual int fetch(uint8_t *) = 0;

	virtual int rate() = 0;

	virtual void ultrasonic(bool) = 0;

	virtual ~Interface() = default;
};

template<int RATE>
class Decoder : public Interface {
	typedef DSP::Complex<float> cmplx;
	typedef DSP::Const<float> Const;
	typedef int16_t code_type;
	static const int spectrum_width = 640, spectrum_height = 64;
	static const int spectrogram_width = 640, spectrogram_height = 64;
	static const int constellation_width = 64, constellation_height = 64;
	static const int peak_meter_width = 16;//, peak_meter_height = 1;
	static const int symbol_length = (1280 * RATE) / 8000;
	static const int guard_length = symbol_length / 8;
	static const int extended_length = symbol_length + guard_length;
	static const int filter_length = (((33 * RATE) / 8000) & ~3) | 1;
	static const int dB_min = -96, dB_max = 0;
	static const int carrier_count_max = 512;
	static const int data_bits = 43040;
	static const int sync_seq_len = 127;
	static const int sync_seq_off = 1 - sync_seq_len;
	static const int sync_seq_poly = 0b10001001;
	static const int pre_seq_len = 255;
	static const int pre_seq_off = -pre_seq_len / 2;
	static const int pre_seq_poly = 0b100101011;
	static const int buffer_length = 4 * extended_length;
	static const int search_position = extended_length;
	static const int mod_bits_max = 3;
	DSP::FastFourierTransform<symbol_length, cmplx, -1> fwd;
	FrequencySync<float, cmplx, search_position, symbol_length / 2, guard_length> sync;
	DSP::BlockDC<float, float> block_dc;
	DSP::Hilbert<cmplx, filter_length> hilbert;
	DSP::BipBuffer<cmplx, buffer_length> buffer;
	DSP::TheilSenEstimator<float, carrier_count_max> tse;
	DSP::Phasor<cmplx> osc;
	DSP::Hann<float> hann;
	DSP::LowPass2<float> lowpass;
	DSP::Coeffs<symbol_length, float, true> window;
	CODE::CRC<uint16_t> crc;
	CODE::OrderedStatisticsDecoder<255, 71, 3> osd;
	Polar<code_type> polar;
	cmplx temp[extended_length], freq[symbol_length], prev[carrier_count_max], cons[carrier_count_max];
	float power[spectrum_width]{}, index[carrier_count_max]{}, phase[carrier_count_max]{};
	code_type code[65536];
	int8_t generator[255 * 71];
	int8_t soft[pre_seq_len];
	uint8_t data[(pre_seq_len + 7) / 8];
	int prev_peak = 0;
	int carrier_count = 0;
	int symbol_count = 0;
	int symbol_number = 0;
	int carrier_offset = 0;
	int mod_bits = 0;
	int symbol_position = search_position + 2 * extended_length;
	int timing_shift = 0;
	float timing_error = 0;
	float timing_drift = 0;
	float frame_scale = 0;
	int cached_mode = 0;
	int operation_mode = 0;
	uint64_t cached_call = 0;
	uint64_t call_sign = 0;
	bool ultrasonic_enabled = false;
	bool analytic_input = false;

	static uint32_t argb(float a, float r, float g, float b) {
		a = std::clamp<float>(a, 0, 1);
		r = std::clamp<float>(r, 0, 1);
		g = std::clamp<float>(g, 0, 1);
		b = std::clamp<float>(b, 0, 1);
		r *= a;
		g *= a;
		b *= a;
		r = std::sqrt(r);
		g = std::sqrt(g);
		b = std::sqrt(b);
		int A = (int) std::nearbyint(255 * a);
		int R = (int) std::nearbyint(255 * r);
		int G = (int) std::nearbyint(255 * g);
		int B = (int) std::nearbyint(255 * b);
		return (A << 24) | (R << 16) | (G << 8) | (B << 0);
	}

	static uint32_t rainbow(float v) {
		v = std::clamp<float>(v, 0, 1);
		float t = 4 * v - 2;
		return argb(4 * v, t, 1 - std::abs(t), -t);
	}

	static int bin(int carrier) {
		return (carrier + symbol_length) % symbol_length;
	}

	static int nrz(bool bit) {
		return 1 - 2 * bit;
	}

	static void base37(int8_t *str, uint64_t val, int len) {
		for (int i = len - 1; i >= 0; --i, val /= 37)
			str[i] = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[val % 37];
	}

	const cmplx *syncSeq() {
		CODE::MLS seq(sync_seq_poly);
		for (int i = 0; i < symbol_length / 2; ++i)
			freq[i] = 0;
		for (int i = 0; i < sync_seq_len; ++i)
			freq[(i + sync_seq_off / 2 + symbol_length / 2) % (symbol_length / 2)] = nrz(seq());
		return freq;
	}

	void update_peak_meter(uint32_t *pixels, const int16_t *samples, int channel) {
		int peak = 0;
		switch (channel) {
			case 1:
			case 2:
				for (int i = channel - 1; i < 2 * extended_length; i += 2)
					peak = std::max(peak, std::abs((int) samples[i]));
				break;
			case 3:
			case 4:
				for (int i = 0; i < 2 * extended_length; ++i)
					peak = std::max(peak, std::abs((int) samples[i]));
				break;
			default:
				for (int i = 0; i < extended_length; ++i)
					peak = std::max(peak, std::abs((int) samples[i]));
		}
		int num = (peak * peak_meter_width + 16384) / 32768;
		int cnt = std::max(prev_peak, num);
		prev_peak = num;
		for (int i = 0; i < peak_meter_width; ++i) {
			uint32_t color = 0x20000000;
			if (i < cnt)
				color |= 0xff000000;
			if (i >= (peak_meter_width * 9) / 10)
				color |= 0x00ff0000;
			else if (i < peak_meter_width / 4)
				color |= 0x00ffff00;
			else
				color |= 0x0000ff00;
			pixels[i] = color;
		}
	}

	void update_spectrum(uint32_t *pixels, uint32_t tint) {
		Image<uint32_t, spectrum_width, spectrum_height> img(pixels);
		img.fill(0);
		auto pos = [this, img](int i) {
			return (int) std::nearbyint((1 - power[i]) * (img.height - 1));
		};
		tint |= 0xff000000;
		for (int i = 1, j = pos(0), k; i < img.width; ++i, j = k)
			img.line(i - 1, j, i, k = pos(i), tint);
	}

	void update_spectrogram(uint32_t *pixels) {
		std::memmove(pixels + spectrogram_width, pixels, sizeof(uint32_t) * spectrogram_width * (spectrogram_height - 1));
		for (int i = 0; i < spectrogram_width; ++i)
			pixels[i] = rainbow(power[i]);
	}

	void update_constellation(uint32_t *pixels, uint32_t tint) {
		Image<uint32_t, constellation_width, constellation_height> img(pixels);
		img.fill(0);
		tint |= 0xff000000;
		for (int i = 0; i < carrier_count; ++i) {
			float real = cons[i].real();
			float imag = cons[i].imag();
			if (real != 0 && imag != 0)
				img.set((real + 2) * img.width / 4, (imag + 2) * img.height / 4, tint);
		}
	}

	void update_oscilloscope(uint32_t *pixels, uint32_t tint) {
		Image<uint32_t, constellation_width, constellation_height> img(pixels);
		img.fill(0);
		tint |= 0xff000000;
		for (int i = 0; i < extended_length; ++i)
			img.set((temp[i].real() + 1) * img.width / 2, (temp[i].imag() + 1) * img.height / 2, tint);
	}

	cmplx analytic(float real) {
		return hilbert(block_dc(real));
	}

	const cmplx *next_sample(const int16_t *samples, int channel, int i) {
		switch (channel) {
			case 1:
				return buffer(analytic(samples[2 * i] / 32768.f));
			case 2:
				return buffer(analytic(samples[2 * i + 1] / 32768.f));
			case 3:
				return buffer(analytic(((int)samples[2 * i] + (int)samples[2 * i + 1]) / 65536.f));
			case 4:
				return buffer(cmplx(samples[2 * i], samples[2 * i + 1]) / 32768.f);
		}
		return buffer(analytic(samples[i] / 32768.f));
	}

	cmplx mod_map(code_type *b) {
		switch (mod_bits) {
			case 2:
				return PhaseShiftKeying<4, cmplx, code_type>::map(b);
			case 3:
				return PhaseShiftKeying<8, cmplx, code_type>::map(b);
		}
		return 0;
	}

	void mod_hard(code_type *b, cmplx c) {
		switch (mod_bits) {
			case 2:
				PhaseShiftKeying<4, cmplx, code_type>::hard(b, c);
				break;
			case 3:
				PhaseShiftKeying<8, cmplx, code_type>::hard(b, c);
				break;
		}
	}

	void mod_soft(code_type *b, cmplx c, float precision) {
		switch (mod_bits) {
			case 2:
				PhaseShiftKeying<4, cmplx, code_type>::soft(b, c, precision);
				break;
			case 3:
				PhaseShiftKeying<8, cmplx, code_type>::soft(b, c, precision);
				break;
		}
	}

	// the timing drifts by the SFO, which turns the phase of the tones by a slope, and the window may
	// have moved by whole samples since the last symbol, which turns them by the CFO too. Take off what
	// is predicted, as the phase against the nearest constellation points wraps at larger slopes, and
	// the Theil-Sen estimator then gets it wrong. What is left of the slope corrects the prediction, and
	// the window moves whenever it is half a sample off
	void compensate() {
		float predicted = timing_drift - timing_shift;
		for (int i = 0; i < carrier_count; ++i)
			cons[i] *= DSP::polar<float>(1, (i + carrier_offset) * predicted * Const::TwoPi() / symbol_length - timing_shift * sync.cfo_rad);
		// the magnitude of the product is the power of the tone, and the phase of a weak one is mostly noise,
		// which pulls the timing off under SFO, so only the stronger half of the tones goes into the estimate
		for (int i = 0; i < carrier_count; ++i)
			index[i] = norm(cons[i]);
		float limit = DSP::quick_select(index, carrier_count / 2, carrier_count);
		int count = 0;
		for (int i = 0; i < carrier_count; ++i) {
			cmplx con = cons[i];
			if (norm(con) > limit) {
				code_type tmp[mod_bits_max];
				mod_hard(tmp, con);
				index[count] = i + carrier_offset;
				phase[count] = arg(con * conj(mod_map(tmp)));
				++count;
			}
		}
		tse.compute(index, phase, count);
		for (int i = 0; i < carrier_count; ++i)
			cons[i] *= DSP::polar<float>(1, -tse(i + carrier_offset));
		float residual = - tse.slope() * symbol_length / Const::TwoPi();
		timing_error += predicted + residual;
		timing_drift += 0.25f * residual;
		timing_shift = std::nearbyint(timing_error + timing_drift);
		symbol_position += timing_shift;
	}

	// dividing by the tone of the symbol before amplifies its noise where it came out weak, so take
	// curr * conj(prev), which weighs each tone by its power. One scale for the whole frame, from the
	// power of the tones of the preamble, as normalizing each symbol by its own power undoes that
	// weighting across the symbols of the long frames on fading channels
	void demod() {
		if (symbol_number == 0) {
			float sum = 0;
			for (int i = 0; i < carrier_count; ++i)
				sum += norm(prev[i]);
			frame_scale = sum > 0 ? carrier_count / sum : 0;
		}
		for (int i = 0; i < carrier_count; ++i)
			cons[i] = frame_scale * (freq[bin(i + carrier_offset)] * conj(prev[i]));
	}

	void demodulate(const cmplx *buf) {
		for (int i = 0; i < extended_length; ++i)
			temp[i] = buf[symbol_position + i] * osc();
		fwd(freq, temp);
		demod();
		compensate();
		demap();
		++symbol_number;
		for (int i = 0; i < carrier_count; ++i)
			prev[i] = freq[bin(i + carrier_offset)];
		for (int i = 0; i < symbol_length; ++i)
			freq[i] /= symbol_length;
	}

	// a fixed precision, as the product already carries the power of each tone, which maps the
	// average tone to about 127 in QPSK and 69 in 8PSK, leaving int16_t room for the strong ones
	void demap() {
		for (int i = 0; i < carrier_count; ++i)
			mod_soft(code + mod_bits * (symbol_number * carrier_count + i), cons[i], 90);
	}

	int preamble(const cmplx *buf) {
		DSP::Phasor<cmplx> nco;
		nco.omega(-sync.cfo_rad);
		for (int i = 0; i < symbol_length; ++i)
			temp[i] = buf[sync.symbol_pos + extended_length + i] * nco();
		fwd(freq, temp);
		CODE::MLS seq(pre_seq_poly);
		for (int i = 0; i < pre_seq_len; ++i)
			freq[bin(i + pre_seq_off)] *= nrz(seq());
		// dividing by the tone before amplifies its noise where it came out weak, so take curr * conj(prev)
		// instead, which weighs each tone by its power, normalized to keep the average soft bit
		float sum = 0;
		for (int i = 0; i < pre_seq_len; ++i)
			sum += norm(freq[bin(i - 1 + pre_seq_off)]);
		for (int i = 0; i < pre_seq_len; ++i)
			soft[i] = quantize<int8_t>(16.f, sum > 0 ? (freq[bin(i + pre_seq_off)] * conj(freq[bin(i - 1 + pre_seq_off)])).real() * pre_seq_len / sum : 0.f);
		if (!osd(data, soft, generator))
			return STATUS_FAIL;
		uint64_t md = 0;
		for (int i = 0; i < 55; ++i)
			md |= (uint64_t) CODE::get_be_bit(data, i) << i;
		uint16_t cs = 0;
		for (int i = 0; i < 16; ++i)
			cs |= (uint16_t) CODE::get_be_bit(data, i + 55) << i;
		crc.reset();
		if (crc(md << 9) != cs)
			return STATUS_FAIL;
		cached_mode = md & 255;
		cached_call = md >> 8;
		if (cached_mode < 6 || cached_mode > 13)
			return STATUS_NOPE;
		if (cached_call == 0 || cached_call >= 129961739795077L) {
			cached_call = 0;
			return STATUS_NOPE;
		}
		operation_mode = cached_mode;
		call_sign = cached_call;
		return STATUS_OKAY;
	}

	void prepare() {
		switch (operation_mode) {
			case 6:
				carrier_count = 432;
				symbol_count = 50;
				mod_bits = 3;
				break;
			case 7:
				carrier_count = 400;
				symbol_count = 54;
				mod_bits = 3;
				break;
			case 8:
				carrier_count = 400;
				symbol_count = 81;
				mod_bits = 2;
				break;
			case 9:
				carrier_count = 360;
				symbol_count = 90;
				mod_bits = 2;
				break;
			case 10:
				carrier_count = 512;
				symbol_count = 42;
				mod_bits = 3;
				break;
			case 11:
				carrier_count = 384;
				symbol_count = 56;
				mod_bits = 3;
				break;
			case 12:
				carrier_count = 384;
				symbol_count = 84;
				mod_bits = 2;
				break;
			case 13:
				carrier_count = 256;
				symbol_count = 126;
				mod_bits = 2;
				break;
		}
		carrier_offset = -carrier_count / 2;
		symbol_number = 0;
	}

public:
	Decoder() : sync(syncSeq()), crc(0xA8F4), lowpass(1, symbol_length), window(&hann, &lowpass) {
		CODE::BoseChaudhuriHocquenghemGenerator<255, 71>::matrix(generator, true, {
			0b100011101, 0b101110111, 0b111110011, 0b101101001,
			0b110111101, 0b111100111, 0b100101011, 0b111010111,
			0b000010011, 0b101100101, 0b110001011, 0b101100011,
			0b100011011, 0b100111111, 0b110001101, 0b100101101,
			0b101011111, 0b111111001, 0b111000011, 0b100111001,
			0b110101001, 0b000011111, 0b110000111, 0b110110001});
		block_dc.samples(filter_length);
		osc.omega(-2000, RATE);
		ultrasonic(false);
	}

	int rate() final {
		return RATE;
	}

	// Shredpix offers carriers from 800 Hz, up to 3000 Hz without ultrasonic, so search them with a margin
	// of 500 Hz. Only analytic input can have carriers below zero, the Hilbert transform removes them from
	// real input
	void search_range() {
		float highest = ultrasonic_enabled ? Const::Pi() : 3500 * Const::TwoPi() / RATE;
		float lowest = analytic_input ? -highest : 300 * Const::TwoPi() / RATE;
		sync.carrier_range(lowest, highest);
	}

	void ultrasonic(bool enabled) final {
		ultrasonic_enabled = enabled;
		search_range();
	}

	void cached(float *cfo, int32_t *mode, int8_t *call) final {
		*cfo = sync.cfo_rad * (RATE / Const::TwoPi());
		*mode = cached_mode;
		base37(call, cached_call, 9);
	}

	int fetch(uint8_t *payload) final {
		int result = polar(payload, code, operation_mode);
		CODE::Xorshift32 scrambler;
		for (int i = 0; i < data_bits / 8; ++i)
			payload[i] ^= scrambler();
		return result;
	}

	int process(uint32_t *spectrum_pixels, uint32_t *spectrogram_pixels, uint32_t *constellation_pixels, uint32_t *peak_meter_pixels, const int16_t *audio_buffer, int channel_select, int color_tint) final {
		if (analytic_input != (channel_select == 4)) {
			analytic_input = channel_select == 4;
			search_range();
		}
		update_peak_meter(peak_meter_pixels, audio_buffer, channel_select);
		int status = STATUS_OKAY;
		const cmplx *buf;
		for (int i = 0; i < extended_length; ++i) {
			buf = next_sample(audio_buffer, channel_select, i);
			if (sync(buf)) {
				status = preamble(buf);
				if (status == STATUS_OKAY) {
					osc.omega(-sync.cfo_rad);
					symbol_position = sync.symbol_pos + extended_length + i;
					prepare();
					timing_shift = 0;
					timing_error = 0;
					timing_drift = 0;
					status = STATUS_SYNC;
				}
			}
		}
		if (status == STATUS_SYNC) {
			for (int i = 0; i < extended_length; ++i)
				temp[i] = buf[symbol_position + i] * osc();
			update_oscilloscope(constellation_pixels, color_tint);
			fwd(freq, temp);
			for (int i = 0; i < carrier_count; ++i)
				prev[i] = freq[bin(i + carrier_offset)];
			for (int i = 0; i < symbol_length; ++i)
				freq[i] /= symbol_length;
		} else if (symbol_number < symbol_count) {
			// the window drifted past the newest samples: the symbol is not complete yet, so wait for it
			if (symbol_position > buffer_length - extended_length) {
				symbol_position -= extended_length;
			} else {
				demodulate(buf);
				// the window drifted before the oldest samples: the next symbol is already complete
				if (symbol_position < 0 && symbol_number < symbol_count) {
					symbol_position += extended_length;
					demodulate(buf);
				}
				update_constellation(constellation_pixels, color_tint);
				if (symbol_number == symbol_count)
					status = STATUS_DONE;
			}
		} else {
			if (symbol_position < 0 || symbol_position > buffer_length - extended_length)
				symbol_position = search_position + 2 * extended_length;
			for (int i = 0; i < extended_length; ++i)
				temp[i] = buf[symbol_position + i] * osc();
			update_oscilloscope(constellation_pixels, color_tint);
			for (int i = 0; i < symbol_length; ++i)
				temp[i] *= window[i];
			fwd(freq, temp);
		}
		for (int i = 0; i < spectrum_width; ++i)
			power[i] = std::clamp<float>((DSP::decibel(norm(freq[bin(i - spectrum_width / 2)])) - dB_min) / (dB_max - dB_min), 0, 1);
		update_spectrum(spectrum_pixels, color_tint);
		update_spectrogram(spectrogram_pixels);
		return status;
	}
};
