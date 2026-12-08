// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "USB/shared/ringbuffer.h"
#include "USB/USB.h"
#include "audiodev.h"

#include <mutex>
#include <string>
#include <vector>

namespace usb_mic
{
	namespace audiodev_ios
	{
		// AVAudioEngine-backed capture device for iOS/tvOS, the counterpart of
		// audiodev-oboe on Android. cubeb cannot capture on iOS (its AudioUnit
		// backend is disabled for embedded SDKs), so the emulated USB
		// microphones (SingStar, and the mic inside the SEGA Seamic) read from
		// here instead. Input only: nothing on iOS needs an emulated USB
		// speaker, so sink streams fail Start() and callers keep their noop
		// fallback.
		//
		// The device name is a marker, not an enumeration: "ios_default" (and
		// "cubeb_default", the backend-neutral default marker shared with the
		// other backends) both open the system default microphone route.
		class IOSAudioDevice final : public AudioDevice
		{
		public:
			IOSAudioDevice(AudioDir dir, u32 channels, std::string devname, s32 latency);
			~IOSAudioDevice();

			static std::vector<std::pair<std::string, std::string>> GetDeviceList(bool input);

			uint32_t GetBuffer(short* buff, uint32_t frames) override;
			uint32_t SetBuffer(short* buff, uint32_t frames) override;
			bool GetFrames(uint32_t* size) override;
			void SetResampling(int samplerate) override;
			bool Start() override;
			void Stop() override;

		protected:
			void ResetBuffers();

		private:
			u32 mSampleRate = 48000;
			u32 mLatency = 50;
			std::string mDeviceName;

			// AVAudioEngine* / AVAudioConverter*, held as void* so the header
			// stays plain C++ for the translation units that include it through
			// usb-mic.cpp. Owned by this device; created in Start(), released
			// in Stop().
			void* mEngine = nullptr;
			void* mConverter = nullptr;
			bool mRunning = false;

			RingBuffer mBuffer;
			std::mutex mMutex;
		};
	} // namespace audiodev_ios
} // namespace usb_mic
