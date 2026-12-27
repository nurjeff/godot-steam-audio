#include "reverb_eq.hpp"
#include "steam_audio.hpp"
#include <algorithm>
#include <cmath>
#include <complex>

namespace {
using Complex = std::complex<double>;
constexpr double kTau = 6.283185307179586;
constexpr int kFft = 2048;
constexpr int kTaps = 96;
constexpr double kMaxBoost = 12.0;

void fft(std::vector<Complex> &x, bool inverse) {
	const size_t n = x.size();
	for (size_t i = 1, j = 0; i < n; i++) {
		size_t bit = n >> 1;
		for (; j & bit; bit >>= 1) {
			j ^= bit;
		}
		j ^= bit;
		if (i < j) {
			std::swap(x[i], x[j]);
		}
	}
	for (size_t len = 2; len <= n; len <<= 1) {
		const Complex step = std::polar(1.0, (inverse ? kTau : -kTau) / double(len));
		for (size_t i = 0; i < n; i += len) {
			Complex w = 1.0;
			for (size_t k = 0; k < len / 2; k++) {
				const Complex a = x[i + k], b = x[i + k + len / 2] * w;
				x[i + k] = a + b;
				x[i + k + len / 2] = a - b;
				w *= step;
			}
		}
	}
	if (inverse) {
		for (Complex &v : x) {
			v /= double(n);
		}
	}
}

// What the decoder makes of each ambisonic channel alone, as power per bin, both ears averaged.
std::vector<double> channel_power(IPLContext ctx, IPLAudioSettings audio_cfg, IPLHRTF hrtf, IPLAmbisonicsDecodeEffect decoder, int order, int channel) {
	const int block = audio_cfg.frameSize;
	IPLAudioBuffer in{}, out{};
	iplAudioBufferAllocate(ctx, ambisonic_channels_from(order), block, &in);
	iplAudioBufferAllocate(ctx, 2, block, &out);
	IPLAmbisonicsDecodeEffectParams params{};
	params.order = order;
	params.hrtf = hrtf;
	params.binaural = IPL_TRUE;
	params.orientation.right = IPLVector3{ 1.0f, 0.0f, 0.0f };
	params.orientation.up = IPLVector3{ 0.0f, 1.0f, 0.0f };
	params.orientation.ahead = IPLVector3{ 0.0f, 0.0f, -1.0f };
	auto silence = [&] {
		for (int c = 0; c < in.numChannels; c++) {
			std::fill(in.data[c], in.data[c] + block, 0.0f);
		}
	};
	std::vector<Complex> ears[2] = { std::vector<Complex>(kFft), std::vector<Complex>(kFft) };
	iplAmbisonicsDecodeEffectReset(decoder);
	silence();
	iplAmbisonicsDecodeEffectApply(decoder, &params, &in, &out);
	in.data[channel][0] = 1.0f;
	for (int from = 0; from < kFft / 2; from += block) {
		iplAmbisonicsDecodeEffectApply(decoder, &params, &in, &out);
		silence();
		for (int i = 0; i < std::min(block, kFft - from); i++) {
			ears[0][size_t(from + i)] = out.data[0][i];
			ears[1][size_t(from + i)] = out.data[1][i];
		}
	}
	iplAmbisonicsDecodeEffectReset(decoder);
	iplAudioBufferFree(ctx, &in);
	iplAudioBufferFree(ctx, &out);
	fft(ears[0], false);
	fft(ears[1], false);
	std::vector<double> power(kFft / 2 + 1);
	for (size_t k = 0; k < power.size(); k++) {
		power[k] = 0.5 * (std::norm(ears[0][k]) + std::norm(ears[1][k]));
	}
	return power;
}

// Steam Audio's low, middle and high band filters (iir.cpp) over the same noise, added up.
double band_sum(double hz, double rate) {
	const double low = 800.0, high = 8000.0;
	const Complex z = std::polar(1.0, -kTau * hz / rate);
	auto pass = [&](double cutoff, double sign) {
		const double w = kTau * cutoff / rate, c = std::cos(w), a = std::sin(w) / (2.0 * 0.707);
		const double b = (1.0 - sign * c) * 0.5;
		return b * (1.0 + 2.0 * sign * z + z * z) / (1.0 + a - 2.0 * c * z + (1.0 - a) * z * z);
	};
	const double middle = std::sqrt(low * high), w = kTau * middle / rate, a = std::sin(w) * (high - low) / middle * 0.5;
	const Complex band = a * (1.0 - z * z) / (1.0 + a - 2.0 * std::cos(w) * z + (1.0 - a) * z * z);
	return std::norm(pass(low, 1.0) + band + pass(high, -1.0));
}
} // namespace

std::vector<float> make_reverb_eq(IPLContext ctx, IPLAudioSettings audio_cfg, IPLHRTF hrtf, IPLAmbisonicsDecodeEffect decoder, int order) {
	const double rate = double(audio_cfg.samplingRate);
	const size_t bins = kFft / 2 + 1;
	std::vector<double> omni(bins), all(bins, 0.0);
	for (int channel = 0; channel < ambisonic_channels_from(order); channel++) {
		const std::vector<double> power = channel_power(ctx, audio_cfg, hrtf, decoder, order, channel);
		if (channel == 0) {
			omni = power;
		}
		for (size_t k = 0; k < bins; k++) {
			all[k] += power[k];
		}
	}
	// Reverb lies between sound from everywhere at once (the first channel alone) and separate
	// reflections (all channels). A direction of its own comes through the HRTF flat on average.
	std::vector<double> loss(bins);
	for (size_t k = 0; k < bins; k++) {
		loss[k] = std::sqrt(omni[k] * all[k]) / (2.0 * kTau) * band_sum(double(k) * rate / kFft, rate);
	}
	// 10 ms of noise between -1 and 1, scaled to an energy that lacks a sphere's 4 pi.
	const double level = std::sqrt(2.0 * kTau * 3.0 / (0.01 * rate));

	std::vector<Complex> spectrum(kFft);
	for (size_t k = 0; k < bins; k++) {
		const double center = std::clamp(double(k) * rate / kFft, 100.0, 16000.0) * kFft / rate;
		const size_t from = size_t(center * 0.89), to = std::max(size_t(center * 1.12), from + 1);
		double mean = 0.0;
		for (size_t j = from; j <= to; j++) {
			mean += loss[j];
		}
		mean /= double(to - from + 1);
		const double gain = level * std::min(1.0 / std::sqrt(std::max(mean, 1e-9)), kMaxBoost);
		spectrum[k] = std::log(gain);
		spectrum[(kFft - k) % kFft] = spectrum[k];
	}
	// Minimum phase, by folding the cepstrum: no delay, and nothing sounds ahead of its reflection.
	fft(spectrum, true);
	for (size_t i = 1; i < kFft / 2; i++) {
		spectrum[i] *= 2.0;
		spectrum[kFft - i] = 0.0;
	}
	fft(spectrum, false);
	for (Complex &v : spectrum) {
		v = std::exp(v);
	}
	fft(spectrum, true);
	std::vector<float> taps(kTaps);
	for (int i = 0; i < kTaps; i++) {
		const double fade = i < kTaps / 2 ? 1.0 : 0.5 + 0.5 * std::cos(kTau * 0.5 * double(i - kTaps / 2) / double(kTaps / 2));
		taps[size_t(i)] = float(spectrum[size_t(i)].real() * fade);
	}
	return taps;
}
