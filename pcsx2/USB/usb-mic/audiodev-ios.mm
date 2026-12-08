// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "USB/usb-mic/audiodev-ios.h"
#include "USB/USB.h"
#include "Host.h"
#include "common/Console.h"

#import <AVFoundation/AVFoundation.h>

#include <algorithm>
#include <cstring>

namespace usb_mic
{
	namespace audiodev_ios
	{
		IOSAudioDevice::IOSAudioDevice(AudioDir dir, u32 channels, std::string devname, s32 latency)
			: AudioDevice(dir, channels)
			, mLatency(latency > 0 ? static_cast<u32>(latency) : 50u)
			, mDeviceName(std::move(devname))
		{
		}

		IOSAudioDevice::~IOSAudioDevice()
		{
			Stop();
		}

		std::vector<std::pair<std::string, std::string>> IOSAudioDevice::GetDeviceList(bool input)
		{
			std::vector<std::pair<std::string, std::string>> ret;
			ret.emplace_back("", TRANSLATE_SV("USB", "Not Connected"));
			if (input)
				ret.emplace_back("ios_default", TRANSLATE_SV("USB", "Built-in Microphone"));
			return ret;
		}

		bool IOSAudioDevice::Start()
		{
			if (mRunning)
				Stop();

			if (mAudioDir != AUDIODIR_SOURCE)
			{
				Console.Error("(audiodev_ios) Output streams are not supported on iOS.");
				return false;
			}

			// The emulator's own output runs through the shared session, so switch it to a
			// category that allows capture alongside playback before touching the engine.
			// Without record permission iOS hands the engine silent buffers; the frontend
			// asks for permission when the device is selected in settings.
			AVAudioSession* session = [AVAudioSession sharedInstance];
			NSError* session_error = nil;
			[session setCategory:AVAudioSessionCategoryPlayAndRecord
					 withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker
						   error:&session_error];
			if (session_error)
				Console.Warning("(audiodev_ios) setCategory failed: %s", session_error.localizedDescription.UTF8String);
			session_error = nil;
			[session setActive:YES error:&session_error];
			if (session_error)
			{
				Console.Error("(audiodev_ios) setActive failed: %s", session_error.localizedDescription.UTF8String);
				return false;
			}

			AVAudioEngine* engine = [[AVAudioEngine alloc] init];
			AVAudioInputNode* input = engine.inputNode;
			AVAudioFormat* hw_format = [input outputFormatForBus:0];
			if (!hw_format || hw_format.sampleRate <= 0)
			{
				Console.Error("(audiodev_ios) No input format available (microphone route missing?).");
				return false;
			}

			// The emulated device consumes interleaved S16 at the rate SetResampling() last
			// asked for (48 kHz for the Seamic's mic); the converter bridges the hardware
			// rate/format to it, the same contract the cubeb backend's stream rate serves.
			AVAudioFormat* target_format = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
																			  sampleRate:mSampleRate
																				channels:mChannels
																			 interleaved:YES];
			AVAudioConverter* converter = [[AVAudioConverter alloc] initFromFormat:hw_format toFormat:target_format];
			if (!target_format || !converter)
			{
				Console.Error("(audiodev_ios) Failed to create the sample rate converter.");
				return false;
			}

			ResetBuffers();

			const double rate_ratio = target_format.sampleRate / hw_format.sampleRate;
			[input installTapOnBus:0
						bufferSize:1024
							format:hw_format
							 block:^(AVAudioPCMBuffer* buffer, AVAudioTime* when) {
								 // Runs on the audio engine's thread; the ring buffer and
								 // its mutex are the same hand-off the cubeb callback uses.
								 const AVAudioFrameCount capacity =
									 static_cast<AVAudioFrameCount>(buffer.frameLength * rate_ratio) + 64;
								 AVAudioPCMBuffer* out_buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:target_format
																							   frameCapacity:capacity];
								 if (!out_buffer)
									 return;

								 __block BOOL supplied = NO;
								 AVAudioConverterInputBlock input_block = ^AVAudioBuffer* _Nullable(
									 AVAudioPacketCount in_number_of_packets, AVAudioStatus* out_status) {
									 if (supplied)
									 {
										 // NoDataNow, not EndOfStream: the tap delivers more
										 // buffers later and the converter keeps its state.
										 *out_status = AVAudioConverterInputStatus_NoDataNow;
										 return nil;
									 }
									 supplied = YES;
									 *out_status = AVAudioConverterInputStatus_HaveData;
									 return buffer;
								 };

								 NSError* convert_error = nil;
								 const AVAudioConverterOutputStatus status =
									 [converter convertToBuffer:out_buffer error:&convert_error withInputFromBlock:input_block];
								 if (status == AVAudioConverterOutputStatus_Error || out_buffer.frameLength == 0)
									 return;

								 const int16_t* data = out_buffer.int16ChannelData[0];
								 if (!data)
									 return;
								 std::lock_guard<std::mutex> lk(mMutex);
								 mBuffer.write(data, out_buffer.frameLength * sizeof(int16_t) * mChannels);
							 }];

			NSError* start_error = nil;
			[engine prepare];
			if (![engine startAndReturnError:&start_error])
			{
				Console.Error("(audiodev_ios) Engine start failed: %s",
					start_error ? start_error.localizedDescription.UTF8String : "unknown error");
				[input removeTapOnBus:0];
				return false;
			}

			mEngine = (__bridge_retained void*)engine;
			mConverter = (__bridge_retained void*)converter;
			mRunning = true;
			Console.WriteLn("(audiodev_ios) Capturing '%s' at %u Hz (%u ch) from a %.0f Hz route.",
				mDeviceName.c_str(), mSampleRate, mChannels, hw_format.sampleRate);
			return true;
		}

		void IOSAudioDevice::Stop()
		{
			if (mEngine)
			{
				AVAudioEngine* engine = (__bridge AVAudioEngine*)mEngine;
				[engine.inputNode removeTapOnBus:0];
				[engine stop];
				CFRelease(mEngine);
				mEngine = nullptr;
			}
			if (mConverter)
			{
				CFRelease(mConverter);
				mConverter = nullptr;
			}
			mRunning = false;
		}

		uint32_t IOSAudioDevice::GetBuffer(short* buff, uint32_t frames)
		{
			if (!mRunning)
				return 0;

			std::lock_guard<std::mutex> lk(mMutex);
			const size_t read_size = frames * sizeof(buff[0]) * GetChannels();
			const size_t bytes_read = mBuffer.read(buff, read_size);
			return static_cast<uint32_t>(bytes_read / sizeof(buff[0]) / GetChannels());
		}

		uint32_t IOSAudioDevice::SetBuffer(short* buff, uint32_t frames)
		{
			// No iOS sink; accept and drop, like the noop device does.
			return frames;
		}

		bool IOSAudioDevice::GetFrames(uint32_t* size)
		{
			if (!mRunning)
			{
				*size = 0;
				return true;
			}

			std::lock_guard<std::mutex> lk(mMutex);
			*size = static_cast<uint32_t>(mBuffer.size() / sizeof(short) / GetChannels());
			return true;
		}

		void IOSAudioDevice::SetResampling(int samplerate)
		{
			const bool was_started = mRunning;

			Stop();

			mSampleRate = static_cast<u32>(samplerate);

			if (was_started)
				Start();

			ResetBuffers();
		}

		void IOSAudioDevice::ResetBuffers()
		{
			std::lock_guard<std::mutex> lk(mMutex);
			const u32 samples = std::max((mSampleRate * mChannels * mLatency) / 1000u, 1024u * mChannels);
			mBuffer.reset(sizeof(u16) * samples);
		}
	} // namespace audiodev_ios
} // namespace usb_mic
