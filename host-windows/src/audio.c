/* Captures whatever the PC is playing, in chunks of 5 ms. */
#define COBJMACROS
#include "host.h"

#include <audioclient.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <stdio.h>

#define CHUNK 960 /* 5 ms of 48 kHz stereo 16-bit */

DEFINE_GUID(CLSID_Enumerator, 0xbcde0395, 0xe52f, 0x467c, 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e);
DEFINE_GUID(IID_Enumerator, 0xa95664d2, 0x9614, 0x4f35, 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6);
DEFINE_GUID(IID_Client, 0x1cb9ad4c, 0xdbfa, 0x4c32, 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2);
DEFINE_GUID(IID_Capture, 0xc8adbd64, 0xe71e, 0x48a0, 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17);

struct audio {
	HANDLE thread;
	volatile int running;
	int test;
	audio_fn fn;
	void *arg;
	uint8_t pending[CHUNK];
	int fill;
};

static void feed(struct audio *a, const uint8_t *data, int bytes)
{
	while (bytes > 0) {
		int i, n = min(bytes, CHUNK - a->fill);

		memcpy(a->pending + a->fill, data, n);
		a->fill += n;
		data += n;
		bytes -= n;
		if (a->fill < CHUNK)
			return;
		a->fill = 0;
		for (i = 0; i < CHUNK && !a->pending[i]; i++)
			;
		if (i < CHUNK) /* silence is not worth the bandwidth */
			a->fn(a->arg, (const int16_t *)a->pending, CHUNK);
	}
}

/* Plays from one output device until it disappears or another becomes the
   default. Returns an error, or S_OK if it makes sense to start over at once. */
static HRESULT capture_device(struct audio *a, IMMDeviceEnumerator *all)
{
	WAVEFORMATEX format = {WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
	IMMDevice *device = NULL;
	IAudioClient *client = NULL;
	IAudioCaptureClient *capture = NULL;
	WCHAR *id = NULL;
	HRESULT hr;
	double checked = now();

	hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, eRender, eConsole, &device);
	if (SUCCEEDED(hr))
		hr = IMMDevice_GetId(device, &id);
	if (SUCCEEDED(hr))
		hr = IMMDevice_Activate(device, &IID_Client, CLSCTX_ALL, NULL, (void **)&client);
	if (SUCCEEDED(hr))
		hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED,
					     AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
						     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
					     1000000, 0, &format, NULL); /* 100 ms of room, not of delay */
	if (SUCCEEDED(hr))
		hr = IAudioClient_GetService(client, &IID_Capture, (void **)&capture);
	if (SUCCEEDED(hr))
		hr = IAudioClient_Start(client);

	while (SUCCEEDED(hr) && a->running) {
		UINT32 frames = 0;
		DWORD flags;
		BYTE *data;

		Sleep(3);
		while (SUCCEEDED(hr = IAudioCaptureClient_GetNextPacketSize(capture, &frames)) && frames) {
			hr = IAudioCaptureClient_GetBuffer(capture, &data, &frames, &flags, NULL, NULL);
			if (FAILED(hr))
				break;
			if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT))
				feed(a, data, frames * 4);
			IAudioCaptureClient_ReleaseBuffer(capture, frames);
		}
		if (now() - checked > 1) { /* headphones plugged in, for example */
			IMMDevice *current = NULL;
			WCHAR *current_id = NULL;
			int changed = 0;

			checked = now();
			if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, eRender, eConsole, &current)) &&
			    SUCCEEDED(IMMDevice_GetId(current, &current_id)))
				changed = wcscmp(id, current_id);
			CoTaskMemFree(current_id);
			if (current)
				IMMDevice_Release(current);
			if (changed)
				break;
		}
	}
	if (capture)
		IAudioCaptureClient_Release(capture);
	if (client) {
		IAudioClient_Stop(client);
		IAudioClient_Release(client);
	}
	if (device)
		IMMDevice_Release(device);
	CoTaskMemFree(id);
	return hr;
}

static DWORD WINAPI audio_thread(void *arg)
{
	struct audio *a = arg;
	IMMDeviceEnumerator *all = NULL;
	int complained = 0;
	HRESULT hr;

	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	if (a->test) { /* a quiet square wave */
		double due = now();
		int i;
		int16_t pcm[CHUNK / 2];

		for (i = 0; i < CHUNK / 2; i++)
			pcm[i] = i / 2 % 80 < 40 ? 2000 : -2000;
		while (a->running) {
			a->fn(a->arg, pcm, CHUNK);
			sleep_until(due += 0.005);
		}
		return 0;
	}
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	hr = CoCreateInstance(&CLSID_Enumerator, NULL, CLSCTX_ALL, &IID_Enumerator, (void **)&all);
	while (SUCCEEDED(hr) && a->running) {
		HRESULT r = capture_device(a, all);
		if (FAILED(r) && !complained) {
			complained = 1;
			log_line("No sound for now (error %08lx). It will start once there is an output device.", (unsigned long)r);
		} else if (SUCCEEDED(r)) {
			complained = 0;
		}
		if (FAILED(r) && a->running)
			Sleep(500);
	}
	if (all)
		IMMDeviceEnumerator_Release(all);
	else
		log_line("Streaming without sound (error %08lx)", (unsigned long)hr);
	CoUninitialize();
	return 0;
}

struct audio *audio_start(int test, audio_fn fn, void *arg)
{
	struct audio *a = calloc(1, sizeof(*a));

	a->test = test;
	a->fn = fn;
	a->arg = arg;
	a->running = 1;
	a->thread = CreateThread(NULL, 0, audio_thread, a, 0, NULL);
	return a;
}

void audio_stop(struct audio *a)
{
	if (!a)
		return;
	a->running = 0;
	WaitForSingleObject(a->thread, INFINITE);
	CloseHandle(a->thread);
	free(a);
}
