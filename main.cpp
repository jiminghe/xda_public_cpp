// Minimal MTi test: configure orientation/gyro/accelerometer/magnetometer output and
// print every packet as a CSV row, stamped with a high-resolution monotonic host clock
// (clock_gettime(CLOCK_MONOTONIC_RAW) - the Linux equivalent of mach_absolute_time()).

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

// Usage: mti_example [port] [rate]   e.g. mti_example /dev/ttyUSB1 200
int main(int argc, char** argv)
{
	signal(SIGINT, onSigint);

	TeeLogger logger;
	std::cout << "Logging to " << logger.fileName() << std::endl;

	// Output rate in Hz for every configured data type.
	uint16_t outputRate = 100;
	if (argc > 2)
		outputRate = (uint16_t)strtoul(argv[2], nullptr, 10);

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
	monitor.setCsvEnabled(true);
	device->addCallbackHandler(&monitor);

	// The output configuration can only be written while in config mode.
	if (!device->gotoConfig())
	{
		std::cout << "Could not put device into config mode: "
				  << resultText(device->lastResult()) << std::endl;
		control->closePort(portInfo.portName().toStdString());
		control->destruct();
		return -1;
	}

	// Quaternion + gyro + accelerometer + magnetometer, plus the packet counter and
	// timestamp so packets can be identified. The counter/timestamp have no real
	// update rate, so they are requested at 0xFFFF ("device maximum"). Note that a
	// frequency of 0 switches an output off entirely, and 0xFFFF on the measurement
	// data types asks for a rate the 115200 baud link cannot carry.
	//
	// XDI_MagneticField (calibrated magnetic field) rather than XDI_RawMag: the
	// MTi-300 accepts XDI_RawMag and echoes it back, but then emits payloads that
	// contain nothing except the counter and timestamp.
	XsOutputConfigurationArray configArray;
	configArray.push_back(XsOutputConfiguration(XDI_PacketCounter, 65535));
	configArray.push_back(XsOutputConfiguration(XDI_SampleTimeFine, 65535));
	configArray.push_back(XsOutputConfiguration(XDI_Quaternion, outputRate));
	configArray.push_back(XsOutputConfiguration(XDI_RateOfTurn, outputRate));
	configArray.push_back(XsOutputConfiguration(XDI_Acceleration, outputRate));
	configArray.push_back(XsOutputConfiguration(XDI_MagneticField, outputRate));
	configArray.push_back(XsOutputConfiguration(XDI_StatusWord, 65535));

	if (!device->setOutputConfiguration(configArray))
	{
		std::cout << "Could not configure device: "
				  << resultText(device->lastResult()) << std::endl;
		control->closePort(portInfo.portName().toStdString());
		control->destruct();
		return -1;
	}

	// setOutputConfiguration() rewrites configArray with what the device actually accepted.
	std::cout << "Output configuration:" << std::endl;
	for (XsSize i = 0; i < configArray.size(); ++i)
		std::cout << "  0x" << std::hex << std::setw(4) << std::setfill('0')
				  << (int)configArray[i].m_dataIdentifier << std::dec << std::setfill(' ')
				  << " @ " << configArray[i].m_frequency << " Hz" << std::endl;

	if (!device->gotoMeasurement())
	{
		std::cout << "Could not put device into measurement mode: "
				  << resultText(device->lastResult()) << std::endl;
		control->closePort(portInfo.portName().toStdString());
		control->destruct();
		return -1;
	}

	std::cout << "Streaming data (Ctrl-C to stop)..." << std::endl;
	std::cout << DeviceMonitor::csvHeader() << std::endl;

	const uint64_t stallTimeout = 2000000000ull;	// warn if no packet for 2 seconds
	const uint64_t probeTimeout = 5000000000ull;	// then ask the device itself at 5 seconds
	const std::string portName = portInfo.portName().toStdString();
	uint64_t lastSeenPacketNs = nowNs();
	bool stalled = false;
	bool probed = false;
	bool lostConnection = false;

	while (s_running)
	{
		XsTime::msleep(10);

		// Print whatever the callbacks logged since the last pass.
		for (auto const& line : monitor.takeLog())
			std::cout << std::fixed << std::setprecision(3)
					  << "[" << uptime() << "s] " << line << std::endl;

		for (auto const& row : monitor.takeRows())
			std::cout << row << '\n';
		std::cout.flush();

		if (monitor.disconnected())
		{
			lostConnection = true;
			break;
		}

		// Backstop for transports that stop delivering data without reporting an
		// error: no packets for a while means something is wrong with the link.
		//
		// Read the packet timestamp before the current time, and never subtract the
		// other way around: the data thread can stamp a packet in between the two
		// reads, and an unsigned underflow there would look like a stall of 2^64 ns.
		uint64_t packetNs = monitor.lastPacketNs();
		if (packetNs != 0)
			lastSeenPacketNs = packetNs;
		uint64_t now = nowNs();
		uint64_t silence = now > lastSeenPacketNs ? now - lastSeenPacketNs : 0;

		if (silence > stallTimeout)
		{
			if (!stalled)
			{
				stalled = true;
				std::cout << std::fixed << std::setprecision(3)
						  << "[" << uptime() << "s] WARNING: no data for "
						  << (double)silence / 1e9
						  << " s - checking the link..." << std::endl;
			}

			// First definitive answer: an unplugged USB sensor takes its port node
			// with it.
			if (!portExists(portName))
			{
				monitor.markDisconnected("CONFIRMED: " + portName
										 + " no longer exists - the sensor is unplugged.");
				continue;	// handled by the disconnected() check at the top of the loop
			}

			// The port is still there, so the sensor may be plugged in but mute (cable
			// to the sensor pulled, power lost, firmware wedged). Ask it directly:
			// gotoConfig is a command that has to be acknowledged, so a failure here
			// means the device is not answering at all.
			if (!probed && silence > probeTimeout)
			{
				probed = true;
				std::cout << std::fixed << std::setprecision(3)
						  << "[" << uptime() << "s] Port still present, asking the device..." << std::endl;

				if (!device->gotoConfig())
				{
					monitor.markDisconnected("CONFIRMED: the device does not answer commands: "
											 + resultText(device->lastResult()));
					continue;
				}

				std::cout << std::fixed << std::setprecision(3)
						  << "[" << uptime() << "s] Device still answers commands - "
						  << "it stopped streaming, restarting measurement." << std::endl;
				if (!device->gotoMeasurement())
				{
					monitor.markDisconnected("CONFIRMED: could not restart measurement: "
											 + resultText(device->lastResult()));
					continue;
				}
				lastSeenPacketNs = nowNs();
			}
		}
		else if (stalled)
		{
			stalled = false;
			probed = false;
			std::cout << std::fixed << std::setprecision(3)
					  << "[" << uptime() << "s] Data flow resumed." << std::endl;
		}
	}

	// Drain anything the callbacks produced while we were breaking out of the loop.
	for (auto const& row : monitor.takeRows())
		std::cout << row << '\n';
	for (auto const& line : monitor.takeLog())
		std::cout << std::fixed << std::setprecision(3)
				  << "[" << uptime() << "s] " << line << std::endl;

	if (lostConnection)
	{
		XsResultValue err = monitor.lastError();
		std::cout << "\nSensor disconnected"
				  << (err != XRV_OK ? ": " + resultText(err) : std::string("."))
				  << "\nTotal packets received: " << monitor.packets() << std::endl;
		device->removeCallbackHandler(&monitor);
		control->closePort(portInfo.portName().toStdString());
		control->destruct();
		return 1;
	}

	std::cout << "\nStopping..." << std::endl;
	device->removeCallbackHandler(&monitor);
	if (!device->gotoConfig())
		std::cout << "Could not put device into config mode: "
				  << resultText(device->lastResult()) << std::endl;
	control->closePort(portInfo.portName().toStdString());
	control->destruct();
	return 0;
}
