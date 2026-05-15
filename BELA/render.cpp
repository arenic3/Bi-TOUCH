#include <Bela.h>
#include <libraries/Trill/Trill.h>
#include <libraries/DelayLine/DelayLine.h>
#include <libraries/WSServer/WSServer.h>
#include <libraries/AudioFile/AudioFile.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>
#include <unistd.h>

#define DEFAULT_HP_LEVEL +12.0

//globals for WS server, touch sensor data, delay params, audio sample & class instances
constexpr int kWsPort = 5555;
constexpr const char* kWsAddress = "hydra";

constexpr float kMaxDelaySeconds = 2.0f;
constexpr float kMinMappedDelay = 0.03f;
constexpr float kMaxMappedDelay = 1.00f;
constexpr float kMaxFeedback = 0.95f;

constexpr unsigned int kTrillSleepTimeUs = 25000;
constexpr float kWebSocketSendRate = 30.0f;

Trill sensor;
DelayLine gDelay;
WSServer wsServer;

std::atomic<float> gTouchPosX = {0.0};
std::atomic<float> gTouchPosY = {0.0};
std::atomic<float> gTouchSize  {0.0};

float gSampleRate = 44100.0f;
float gDelaySecondsSmoothed = 0.25f;
float gFeedbackSmoothed = 0.25f;
float gWetSmoothed = 0.0f;
float gTouchGateSmoothed = 0.0f;

const std::string gSample = "metalpipe.wav";
std::vector<float> gSampleData;
unsigned int gSampleReadPtr = 0;

float gSleep = 25000;
float gTimeP = 0015;

//Helper functions for smooth touch sensor -> delay manipulation
static inline float clampf(float x, float lo, float hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

static inline float clamp1(float x)
{
	return clampf(x, 0.0f, 1.0f);
}

static inline float lerp(float a, float b, float t)
{
	return a + (b - a) * t;
}

//Read & handle touch input, derived from official BELA Trill examples
void readTrillLoop(void*)
{
	while(!Bela_stopRequested())
	{
		sensor.readI2C();

		unsigned int vertTouches = sensor.getNumTouches();
		unsigned int horiTouches = sensor.getNumHorizontalTouches();

		bool touching = vertTouches > 0 || horiTouches > 0;

		if(touching)
		{
			if(horiTouches > 0)
				gTouchPosX.store(clamp1(sensor.compoundTouchHorizontalLocation()));
			if(vertTouches >0)
				gTouchPosY.store(clamp1(sensor.compoundTouchLocation()));
			float size = sensor.compoundTouchSize();
			gTouchSize.store(clamp1(size * 3.0f));
		}
		else
		{
			gTouchSize.store(0.0f);
		}

		usleep(kTrillSleepTimeUs);
	}
}

bool setup(BelaContext *context, void *userData)
{
	gSampleRate = context->audioSampleRate;
	
	gSampleData = AudioFileUtilities::loadMono(gSample);
	
	//exception handling -> audio files
	if(gSampleData.empty())
	{
		fprintf(stderr, "Unable to load file: %s\n", gSample.c_str());
		return false;
	}
	
	gSampleReadPtr = 0;
	rt_printf("Loaded audio file: %s, %u samples\n", gSample.c_str(), (unsigned int)gSampleData.size());

	float maxDelayMs = kMaxDelaySeconds * 1000.0f;
	
	//exception handling -> delay
	if(gDelay.setup(maxDelayMs, context->audioSampleRate, 1) != 0)
	{
		fprintf(stderr, "FUCK YOU TWICE\n");
		return false;
	}
	
	gDelay.setDelayTime(250.0f);
	gDelay.setFeedbackGain(0.0f);
	gDelay.setWetDryMix(0.0f);

	//exception handling -> Trill
	if(sensor.setup(1, Trill::SQUARE) != 0)
	{
		fprintf(stderr, "trill error\n");
		return false;
	}

	sensor.printDetails();

	//start TRILL reader task & WS server
	Bela_runAuxiliaryTask(readTrillLoop);
	wsServer.setup(kWsPort);
	wsServer.addAddress(kWsAddress);

	rt_printf("Hydra WebSocket server running at ws://bela.local:%d/%s\n", kWsPort, kWsAddress);
	return true;
}

void render(BelaContext *context, void *userData)
{
	static unsigned int wsCounter = 0;
	const unsigned int wsSendInterval = static_cast<unsigned int>(context->audioSampleRate / kWebSocketSendRate);

	//x&y -> delay time & feedback control, touchsize -> wet/dry mix
	float touch = gTouchSize.load();
	float x = gTouchPosX.load();
	float y = gTouchPosY.load();
	float targetDelaySeconds = lerp(kMinMappedDelay, kMaxMappedDelay, x);
	float targetTouchGate = clamp1(touch * 2.0f);
	float targetFeedback = y * kMaxFeedback * targetTouchGate;
	float targetWet = clamp1(touch * 1.25f);

	for(unsigned int n = 0; n < context->audioFrames; ++n)
	{
		//per-sample smoothing to reduce clicks
		const float smoothing = 0.001f;

		gDelaySecondsSmoothed += smoothing * (targetDelaySeconds - gDelaySecondsSmoothed);
		gFeedbackSmoothed += smoothing * (targetFeedback - gFeedbackSmoothed);
		gWetSmoothed += smoothing * (targetWet - gWetSmoothed);
		gTouchGateSmoothed += smoothing * (targetTouchGate - gTouchGateSmoothed);

		gDelay.setDelayTime(gDelaySecondsSmoothed * 1000.0f);
		gDelay.setFeedbackGain(gFeedbackSmoothed);
		gDelay.setWetDryMix(gWetSmoothed);

		float sample = 0.0f;
		
		if(!gSampleData.empty() && gTouchGateSmoothed > 0.001f)
		{
			sample = gSampleData[gSampleReadPtr];
			
			gSampleReadPtr++;
			
			if(gSampleReadPtr >= gSampleData.size())
				gSampleReadPtr = 0;
		}
		
		float in = sample * gTouchGateSmoothed;
		float out = gDelay.process(in);
		
		for(unsigned int ch = 0; ch < context->audioOutChannels; ++ch)
			audioWrite(context, n, ch, out);

		//WS datastreaam -> sends to hydra ~30hz
		wsCounter++;

		if(wsCounter >= wsSendInterval)
		{
			wsCounter = 0;

			char msg[256];

			snprintf(
				msg,
				sizeof(msg),
				"{\"touch\":%.4f,\"x\":%.4f,\"y\":%.4f,\"delay\":%.4f,\"feedback\":%.4f,\"wet\":%.4f}",
				touch,
				x,
				y,
				gDelaySecondsSmoothed,
				gFeedbackSmoothed,
				gWetSmoothed
			);

			wsServer.sendRt(kWsAddress, msg);
		}
	}
}

void cleanup(BelaContext *context, void *userData)
{

}