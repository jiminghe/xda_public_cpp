// Reliability test for MTi communication: repeat the config -> measure -> config
// cycle 100 times, streaming for 10 seconds per cycle and idling in config mode
// for 3 seconds in between. Every step that fails, every XDA error and every
// disconnect is reported, and a summary is printed at the end.

#include "devicemonitor.h"
#include "logger.h"

#include <xscontroller/xscontrol_def.h>
#include <xscontroller/xsscanner.h>
#include <xscommon/journaller.h>
#include <xstypes/xsdataidentifier.h>
#include <xstypes/xsoutputconfiguration.h>
#include <xstypes/xsoutputconfigurationarray.h>
#include <xstypes/xstime.h>

#include <csignal>
#include <cstdlib>
#include <iomanip>
#include <iostream>

// Required by xspublic
Journaller* gJournal = 0;

static volatile sig_atomic_t s_running = 1;
static void onSigint(int) { s_running = 0; }

// Prefixes every line with the seconds since program start.
static std::ostream& stamped()
{
	std::cout << std::fixed << std::setprecision(3) << "[" << uptime() << "s] ";
	return std::cout;
}

// Prints whatever the callbacks queued, and drops the CSV rows (not used here).
static void drainMonitor(DeviceMonitor& monitor)
{
	for (auto const& line : monitor.takeLog())
		stamped() << line << std::endl;
}

// The port the test runs on, so the wait loop can check whether it is still there.
static std::string s_portName;

// Sleeps in short steps while draining the monitor, so errors surface as they
// happen rather than at the end of the wait. Returns false if the sensor was
// disconnected or the user interrupted.
static bool waitWhileDraining(DeviceMonitor& monitor, uint64_t durationNs)
{
	uint64_t deadline = nowNs() + durationNs;
	while (s_running && nowNs() < deadline)
	{
		XsTime::msleep(20);
		drainMonitor(monitor);

		// XDA does not notice a yanked USB cable (see portExists), so check the port
		// node ourselves - its disappearance is proof the sensor is gone.
		if (!s_portName.empty() && !portExists(s_portName))
			monitor.markDisconnected("CONFIRMED: " + s_portName
									 + " no longer exists - the sensor is unplugged.");

		if (monitor.disconnected())
		{
			drainMonitor(monitor);
			return false;
		}
	}
	return s_running != 0;
}

// Fills in the output configuration used for every cycle. See main.cpp for why
// XDI_MagneticField is used instead of XDI_RawMag and why the rate matters.
static XsOutputConfigurationArray makeConfiguration(uint16_t outputRate)
{
	XsOutputConfigurationArray config;
	config.push_back(XsOutputConfiguration(XDI_PacketCounter, 65535));
	config.push_back(XsOutputConfiguration(XDI_SampleTimeFine, 65535));
	config.push_back(XsOutputConfiguration(XDI_Quaternion, outputRate));
	config.push_back(XsOutputConfiguration(XDI_RateOfTurn, outputRate));
	config.push_back(XsOutputConfiguration(XDI_Acceleration, outputRate));
	config.push_back(XsOutputConfiguration(XDI_MagneticField, outputRate));
	config.push_back(XsOutputConfiguration(XDI_StatusWord, 65535));
	return config;
}

// Usage: config_measure_cycling_test [port] [rate] [cycles]
int main(int argc, char** argv)
{
	signal(SIGINT, onSigint);

	TeeLogger logger;
	std::cout << "Logging to " << logger.fileName() << std::endl;

	uint16_t outputRate = 100;
	if (argc > 2)
		outputRate = (uint16_t)strtoul(argv[2], nullptr, 10);

	int totalCycles = 100;
	if (argc > 3)
		totalCycles = (int)strtol(argv[3], nullptr, 10);

	const uint64_t measureNs = 10000000000ull;	// stream for 10 seconds
	const uint64_t idleNs = 3000000000ull;		// then idle in config mode for 3 seconds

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
		std::cout << "Could not open port: " << resultText(control->lastResult()) << std::endl;
		control->destruct();
		return -1;
	}

	XsDevice* device = control->device(portInfo.deviceId());
	if (device == nullptr)
	{
		std::cout << "Could not create device object: " << resultText(control->lastResult()) << std::endl;
		control->closePort(portInfo.portName().toStdString());
		control->destruct();
		return -1;
	}

	DeviceMonitor monitor;
	device->addCallbackHandler(&monitor);
	s_portName = portInfo.portName().toStdString();

	std::cout << "Cycling config -> measurement -> config " << totalCycles
			  << " times at " << outputRate << " Hz ("
			  << (double)measureNs / 1e9 << " s measuring, "
			  << (double)idleNs / 1e9 << " s idle). Ctrl-C to stop." << std::endl;

	// Expected packet count for one measurement stretch, used to judge each cycle.
	const uint64_t expected = (uint64_t)((double)measureNs / 1e9 * outputRate);
	const uint64_t minimumOk = expected * 95 / 100;	// tolerate a few packets around the transitions

	int cyclesRun = 0;
	int cyclesOk = 0;
	int configFailures = 0;
	int setOutputFailures = 0;
	int measurementFailures = 0;
	int shortDataCycles = 0;
	bool lostConnection = false;

	for (int cycle = 1; cycle <= totalCycles && s_running && !lostConnection; ++cycle)
	{
		++cyclesRun;
		bool cycleOk = true;
		monitor.resetCounters();

		stamped() << "--- cycle " << cycle << "/" << totalCycles << " ---" << std::endl;

		if (!device->gotoConfig())
		{
			++configFailures;
			cycleOk = false;
			stamped() << "FAIL cycle " << cycle << ": gotoConfig: "
					  << resultText(device->lastResult()) << std::endl;
		}

		XsOutputConfigurationArray config = makeConfiguration(outputRate);
		if (!device->setOutputConfiguration(config))
		{
			++setOutputFailures;
			cycleOk = false;
			stamped() << "FAIL cycle " << cycle << ": setOutputConfiguration: "
					  << resultText(device->lastResult()) << std::endl;
		}

		if (!device->gotoMeasurement())
		{
			++measurementFailures;
			cycleOk = false;
			stamped() << "FAIL cycle " << cycle << ": gotoMeasurement: "
					  << resultText(device->lastResult()) << std::endl;
		}

		uint64_t measureStart = nowNs();
		bool alive = waitWhileDraining(monitor, measureNs);
		double measured = (double)(nowNs() - measureStart) / 1e9;
		uint64_t packets = monitor.packets();

		if (!alive && monitor.disconnected())
			lostConnection = true;

		if (packets < minimumOk)
		{
			++shortDataCycles;
			cycleOk = false;
			stamped() << "FAIL cycle " << cycle << ": received " << packets
					  << " packets in " << std::setprecision(2) << measured
					  << " s, expected about " << expected << std::endl;
		}
		else
		{
			stamped() << "cycle " << cycle << ": " << packets << " packets in "
					  << std::setprecision(2) << measured << " s ("
					  << (double)packets / measured << " Hz)" << std::endl;
		}

		// Back to config mode for the idle stretch.
		if (!lostConnection && !device->gotoConfig())
		{
			++configFailures;
			cycleOk = false;
			stamped() << "FAIL cycle " << cycle << ": gotoConfig after measuring: "
					  << resultText(device->lastResult()) << std::endl;
		}

		if (cycleOk)
			++cyclesOk;

		drainMonitor(monitor);

		if (lostConnection || !s_running)
			break;

		waitWhileDraining(monitor, idleNs);
		if (monitor.disconnected())
			lostConnection = true;
	}

	drainMonitor(monitor);

	std::cout << "\n=== summary ===" << std::endl;
	std::cout << "cycles run                : " << cyclesRun << " of " << totalCycles << std::endl;
	std::cout << "cycles without any failure: " << cyclesOk << std::endl;
	std::cout << "gotoConfig failures       : " << configFailures << std::endl;
	std::cout << "setOutputConfig failures  : " << setOutputFailures << std::endl;
	std::cout << "gotoMeasurement failures  : " << measurementFailures << std::endl;
	std::cout << "cycles with too few packets: " << shortDataCycles << std::endl;

	if (lostConnection)
	{
		XsResultValue err = monitor.lastError();
		std::cout << "STOPPED: sensor disconnected"
				  << (err != XRV_OK ? ": " + resultText(err) : std::string(".")) << std::endl;
	}
	else if (!s_running)
		std::cout << "STOPPED: interrupted by user." << std::endl;

	device->removeCallbackHandler(&monitor);
	if (!lostConnection)
		device->gotoConfig();
	control->closePort(portInfo.portName().toStdString());
	control->destruct();

	bool clean = !lostConnection && cyclesOk == cyclesRun && cyclesRun == totalCycles;
	return clean ? 0 : 1;
}
