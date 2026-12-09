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
			mAlive = false;
			if (mWatchdog.joinable())
				mWatchdog.join();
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
			if (mAudioDir != AUDIODIR_SOURCE)
			{
				Console.Error("(audiodev_ios) Output streams are not supported on iOS.");
				return false;
			}

			// Lazy: only record the request here. Switching the shared
			// audio session to PlayAndRecord and running the capture
			// engine from VM boot made every game heavier whenever a mic
			// device was merely selected, including games that never read
			// the microphone. The engine starts on first actual use (see
			// EnsureStarted()) and stops when use ceases.
			mStartRequested = true;
			return true;
		}

		bool IOSAudioDevice::StartEngine()
		{
			if (mRunning)
				StopEngine();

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
			mSessionSwitched = true;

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
									 AVAudioPacketCount in_number_of_packets, AVAudioConverterInputStatus* out_status) {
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

			mEngine = (__bridge void*)engine;
			mConverter = (__bridge void*)converter;
			mRunning = true;
			NoteUse();
			if (!mWatchdog.joinable())
				mWatchdog = std::thread([this]() { WatchdogLoop(); });
			Console.WriteLn("(audiodev_ios) Capturing '%s' at %u Hz (%u ch) from a %.0f Hz route.",
				mDeviceName.c_str(), mSampleRate, mChannels, hw_format.sampleRate);
			return true;
		}

		void IOSAudioDevice::Stop()
		{
			mStartRequested = false;
			std::lock_guard<std::mutex> lk(mStateMutex);
			StopEngine();
		}

		void IOSAudioDevice::StopEngine()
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

			if (mSessionSwitched)
			{
				// Hand the shared session back to plain playback so the
				// frontend's audio leaves the record-capable route. No
				// setActive: the frontend keeps the session alive itself.
				mSessionSwitched = false;
				NSError* restore_error = nil;
				[[AVAudioSession sharedInstance] setCategory:AVAudioSessionCategoryPlayback
													   error:&restore_error];
				if (restore_error)
					Console.Warning("(audiodev_ios) session restore failed: %s",
						restore_error.localizedDescription.UTF8String);
			}
		}

		void IOSAudioDevice::NoteUse()
		{
			mLastUse = std::chrono::steady_clock::now();
		}

		void IOSAudioDevice::EnsureStarted()
		{
			NoteUse();
			if (!mStartRequested || mRunning)
				return;

			std::lock_guard<std::mutex> lk(mStateMutex);
			if (!mStartRequested || mRunning)
				return;

			// A failed start (no mic route yet) is retried at most every
			// few seconds instead of on every USB poll.
			const auto now = std::chrono::steady_clock::now();
			if (now - mLastStartAttempt < std::chrono::seconds(5))
				return;
			mLastStartAttempt = now;
			StartEngine();
		}

		void IOSAudioDevice::WatchdogLoop()
		{
			while (mAlive)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
				if (!mAlive)
					break;
				if (!mRunning)
					continue;
				const auto idle = std::chrono::steady_clock::now() - mLastUse.load();
				if (idle < std::chrono::seconds(4))
					continue;
				std::lock_guard<std::mutex> lk(mStateMutex);
				if (mRunning && std::chrono::steady_clock::now() - mLastUse.load() >= std::chrono::seconds(4))
				{
					Console.WriteLn("(audiodev_ios) Microphone idle; stopping capture and restoring the audio session.");
					StopEngine();
				}
			}
		}

		uint32_t IOSAudioDevice::GetBuffer(short* buff, uint32_t frames)
		{
			EnsureStarted();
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
			EnsureStarted();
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
			// Engine-level stop/start only: the public Stop() would clear
			// the lazy start request that Start() recorded at device open.
			std::lock_guard<std::mutex> lk(mStateMutex);
			const bool was_started = mRunning;

			if (was_started)
				StopEngine();

			mSampleRate = static_cast<u32>(samplerate);

			if (was_started)
				StartEngine();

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
