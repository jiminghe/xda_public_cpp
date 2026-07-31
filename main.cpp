// Command round-trip test: cycles GotoConfig -> ReqFirmwareRevision ->
// ReqProductCode -> GotoMeasurement 100 times and measures, for every command,
// the time between writing the message (Tx) and receiving its reply (Rx).
//
// The commands are sent as raw Xbus messages through sendCustomMessage() so that
// every iteration really goes over the wire - XsDevice::gotoConfig() returns
// early when it thinks the device is already in config mode, and
// firmwareVersion() only returns a cached value.
//
// Timing uses clock_gettime(CLOCK_MONOTONIC_RAW), the Linux equivalent of
// mach_absolute_time().

#include <xscontroller/xscontrol_def.h>
#include <xscontroller/xsdevice_def.h>
#include <xscontroller/xsscanner.h>
#include <xscommon/journaller.h>
#include <xstypes/xsmessage.h>
#include <xstypes/xsxbusmessageid.h>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <vector>

// Required by xspublic
Journaller* gJournal = 0;

static const int CYCLES = 100;
static const int TIMEOUT_MS = 1000;

// High-accuracy monotonic timestamp in nanoseconds.
static uint64_t nowNs()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

struct Command
{
	const char* name;
	XsXbusMessageId id;
	std::vector<double> ms;		// round-trip time per cycle
	int failures = 0;
};

// Sends the command and returns the Tx->Rx time in ms, or -1.0 on timeout/error.
static double timeCommand(XsDevice* device, Command& cmd)
{
	XsMessage snd(cmd.id), rcv;

	uint64_t t0 = nowNs();
	bool ok = device->sendCustomMessage(snd, true, rcv, TIMEOUT_MS);
	uint64_t t1 = nowNs();

	if (!ok)
	{
		++cmd.failures;
		return -1.0;
	}

	double ms = (double)(t1 - t0) / 1e6;
	cmd.ms.push_back(ms);
	return ms;
}

static void printStats(const Command& cmd)
{
	std::cout << std::left << std::setw(20) << cmd.name << std::right << std::fixed << std::setprecision(3);

	if (cmd.ms.empty())
	{
		std::cout << "  no replies (" << cmd.failures << " failures)" << std::endl;
		return;
	}

	std::vector<double> sorted = cmd.ms;
	std::sort(sorted.begin(), sorted.end());

	double sum = 0.0;
	for (double v : sorted)
		sum += v;

	std::cout << "  n=" << std::setw(4) << sorted.size()
			  << "  min=" << std::setw(8) << sorted.front()
			  << "  avg=" << std::setw(8) << sum / (double)sorted.size()
			  << "  p50=" << std::setw(8) << sorted[sorted.size() / 2]
			  << "  p95=" << std::setw(8) << sorted[(size_t)(sorted.size() * 95 / 100)]
			  << "  max=" << std::setw(8) << sorted.back()
			  << "  ms";

	if (cmd.failures)
		std::cout << "  (" << cmd.failures << " failures)";

	std::cout << std::endl;
}

// Usage: mti_example [port]   e.g. mti_example /dev/ttyUSB1
int main(int argc, char** argv)
{
	XsControl* control = XsControl::construct();

	XsPortInfo portInfo;
	if (argc > 1)
	{
		std::cout << "Scanning " << argv[1] << "..." << std::endl;
		portInfo = XsScanner::scanPort(XsString(argv[1]));	// all baudrates
	}
	else
	{
		std::cout << "Scanning for devices..." << std::endl;
		for (auto const& p : XsScanner::scanPorts())
		{
			if (!p.deviceId().isMti() && !p.deviceId().isMtig())
				continue;

			if (portInfo.empty())
				portInfo = p;	// use the first one
			else
				std::cout << "Also found " << p.deviceId().toString().toStdString()
						  << " @ " << p.portName().toStdString()
						  << " (pass the port name as an argument to use it)" << std::endl;
		}
	}

	if (portInfo.empty())
	{
		std::cout << "No MTi device found." << std::endl;
		control->destruct();
		return -1;
	}

	std::cout << "Found device " << portInfo.deviceId().toString().toStdString()
			  << " @ " << portInfo.portName().toStdString()
			  << ", baudrate: " << portInfo.baudrate() << std::endl;

	if (!control->openPort(portInfo.portName().toStdString(), portInfo.baudrate()))
	{
		std::cout << "Could not open port." << std::endl;
		control->destruct();
		return -1;
	}

	XsDevice* device = control->device(portInfo.deviceId());
	if (device == nullptr)
	{
		std::cout << "Could not create device object." << std::endl;
		control->closePort(portInfo.portName().toStdString());
		control->destruct();
		return -1;
	}

	Command commands[] = {
		{"GotoConfig", XMID_GotoConfig, {}, 0},
		{"ReqFirmwareRevision", XMID_ReqFirmwareRevision, {}, 0},
		{"ReqProductCode", XMID_ReqProductCode, {}, 0},
		{"GotoMeasurement", XMID_GotoMeasurement, {}, 0},
	};
	const size_t nCommands = sizeof(commands) / sizeof(commands[0]);

	std::cout << "\nRunning " << CYCLES << " cycles of GotoConfig -> ReqFirmwareRevision"
			  << " -> ReqProductCode -> GotoMeasurement\n" << std::endl;
	std::cout << "cycle       GotoConfig   ReqFwRev  ReqPrdCode   GotoMeas   (ms)" << std::endl;

	for (int cycle = 1; cycle <= CYCLES; ++cycle)
	{
		std::cout << std::setw(5) << cycle << std::fixed << std::setprecision(3);

		for (size_t i = 0; i < nCommands; ++i)
		{
			double ms = timeCommand(device, commands[i]);
			if (ms < 0.0)
				std::cout << std::setw(12) << "timeout";
			else
				std::cout << std::setw(12) << ms;
		}

		std::cout << std::endl;
	}

	// Leave the device in config mode.
	XsMessage snd(XMID_GotoConfig), rcv;
	device->sendCustomMessage(snd, true, rcv, TIMEOUT_MS);

	std::cout << "\nRound-trip time (Tx -> Rx) over " << CYCLES << " cycles:" << std::endl;
	for (size_t i = 0; i < nCommands; ++i)
		printStats(commands[i]);

	control->closePort(portInfo.portName().toStdString());
	control->destruct();
	return 0;
}
