// Minimal MTi test: configure orientation/gyro/accelerometer/magnetometer output and
// print every packet as a CSV row, stamped with a high-resolution monotonic host clock
// (clock_gettime(CLOCK_MONOTONIC_RAW) - the Linux equivalent of mach_absolute_time()).

#include <xscontroller/xscontrol_def.h>
#include <xscontroller/xsdevice_def.h>
#include <xscontroller/xsscanner.h>
#include <xscontroller/xscallback.h>
#include <xscontroller/xsconnectivitystate.h>
#include <xscontroller/xsdevicestate.h>
#include <xscommon/journaller.h>
#include <xstypes/xsdataidentifier.h>
#include <xstypes/xsdatapacket.h>
#include <xstypes/xsoutputconfiguration.h>
#include <xstypes/xsoutputconfigurationarray.h>
#include <xstypes/xsresultvalue.h>
#include <xstypes/xstime.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <mutex>
#include <string>
#include <vector>

// Required by xspublic
Journaller* gJournal = 0;

// High-accuracy monotonic timestamp in nanoseconds.
static uint64_t nowNs()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t s_startNs = nowNs();

// Seconds since program start, for timestamping log lines.
static double uptime()
{
	return (double)(nowNs() - s_startNs) / 1e9;
}

// Renders XsResultValue as "312 (Motion tracker disconnected unexpectedly)".
static std::string resultText(XsResultValue result)
{
	return std::to_string((int)result) + " (" + XsResultValue_toString(result) + ")";
}

// True for the result codes that mean we lost the link to the sensor
// (cable unplugged, port disappeared, port closed under us). Other errors are
// logged but do not end the test; a silent link failure is caught by the
// no-data watchdog in the main loop instead.
static bool isConnectionError(XsResultValue result)
{
	switch (result)
	{
		case XRV_UNEXPECTED_DISCONNECT:	// 312: motion tracker disconnected unexpectedly
		case XRV_NOFILEORPORTOPEN:		// 289: no file or serial port opened
		case XRV_NOPORTOPEN:			// 288: no serial port opened
		case XRV_INPUTCANNOTBEOPENED:	// 267: the i/o device cannot be opened
			return true;
		default:
			return false;
	}
}

// Counts packets/bytes and records errors/connectivity changes. All of this runs
// on the device's own threads, so the work here stays minimal: counters are atomic
// and log lines are queued for the main thread to print.
class DeviceMonitor : public XsCallback
{
public:
	static const char* csvHeader()
	{
		return "host_time,sampletimefine,roll,pitch,yaw,accx,accy,accz,"
			   "gyrx,gyry,gyrz,magx,magy,magz,status";
	}

	uint64_t packets() const { return m_packets; }
	uint64_t lastPacketNs() const { return m_lastPacketNs; }
	bool disconnected() const { return m_disconnected; }
	XsResultValue lastError() const { return (XsResultValue)m_lastError.load(); }

	// Hands over everything logged since the previous call.
	std::vector<std::string> takeLog()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		std::vector<std::string> out;
		out.swap(m_log);
		return out;
	}

	// Hands over the CSV rows collected since the previous call.
	std::vector<std::string> takeRows()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		std::vector<std::string> out;
		out.swap(m_rows);
		return out;
	}

protected:
	void onLiveDataAvailable(XsDevice*, const XsDataPacket* packet) override
	{
		uint64_t now = nowNs();
		uint64_t n = m_packets.fetch_add(1, std::memory_order_relaxed) + 1;
		m_lastPacketNs.store(now, std::memory_order_relaxed);

		// Format here (cheap) but leave the printing to the main thread; fields the
		// packet does not carry are left empty.
		std::ostringstream row;
		// Sub-millisecond resolution is enough to time packet arrivals.
		row << std::fixed << std::setprecision(4) << (double)(now - s_startNs) / 1e9;

		row << ',';
		if (packet->containsSampleTimeFine())
			row << packet->sampleTimeFine();

		row << std::setprecision(2);
		if (packet->containsOrientation())
		{
			XsEuler e = packet->orientationEuler();
			row << ',' << e.roll() << ',' << e.pitch() << ',' << e.yaw();
		}
		else
			row << ",,,";

		appendVector(row, packet->containsCalibratedAcceleration() ? packet->calibratedAcceleration() : XsVector(), 2);
		// Rate of turn is in rad/s, so it needs an extra digit to stay meaningful.
		appendVector(row, packet->containsCalibratedGyroscopeData() ? packet->calibratedGyroscopeData() : XsVector(), 3);
		appendVector(row, packet->containsCalibratedMagneticField() ? packet->calibratedMagneticField() : XsVector(), 2);

		row << ',';
		if (packet->containsStatus())
			row << packet->status();

		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_rows.push_back(row.str());
		}

		// Report once what the packets actually carry: a device can accept an output
		// configuration and still send packets without the requested data. Sampled a
		// few packets in, because the very first ones can still lack orientation.
		if (n == 10)
		{
			std::string contents;
			if (packet->containsOrientation()) contents += " orientation";
			if (packet->containsCalibratedGyroscopeData()) contents += " gyro";
			if (packet->containsCalibratedAcceleration()) contents += " acceleration";
			if (packet->containsCalibratedMagneticField()) contents += " magneticfield";
			if (packet->containsStatus()) contents += " status";
			if (contents.empty())
				log("WARNING: packets contain no measurement data - check the output configuration.");
			else
				log("Packet contents:" + contents);
		}
	}

	// Reported by XDA for device error messages and for I/O failures such as
	// XRV_UNEXPECTED_DISCONNECT when the sensor is physically unplugged.
	void onError(XsDevice*, XsResultValue error) override
	{
		m_lastError.store((int)error, std::memory_order_relaxed);
		log(std::string("ERROR: ") + resultText(error));
		if (isConnectionError(error))
		{
			m_disconnected.store(true, std::memory_order_relaxed);
			log("Sensor connection lost.");
		}
	}

	// Fires when XDA notices the device came or went; a USB/serial unplug ends
	// up here as XCS_Disconnected.
	void onConnectivityChanged(XsDevice*, XsConnectivityState newState) override
	{
		log(std::string("Connectivity: ") + XsConnectivityState_toString(newState));
		if (newState == XCS_Disconnected || newState == XCS_Rejected || newState == XCS_WirelessOutOfRange)
		{
			m_disconnected.store(true, std::memory_order_relaxed);
			log("Sensor connection lost.");
		}
	}

	void onDeviceStateChanged(XsDevice*, XsDeviceState newState, XsDeviceState oldState) override
	{
		log(std::string("Device state: ") + XsDeviceState_toString(oldState)
			+ " -> " + XsDeviceState_toString(newState));
	}

	// Reported when XDA manages to reopen a port it had lost.
	void onRestoreCommunication(const XsString* portName, XsResultValue result) override
	{
		log("Restore communication on " + portName->toStdString() + ": " + resultText(result));
		if (result == XRV_OK)
			m_disconnected.store(false, std::memory_order_relaxed);
	}

private:
	// Writes ",x,y,z" with the given number of decimals, or ",,," for an empty
	// (absent) vector.
	static void appendVector(std::ostringstream& row, XsVector const& v, int decimals)
	{
		if (v.size() < 3)
			row << ",,,";
		else
			row << std::setprecision(decimals)
				<< ',' << v[0] << ',' << v[1] << ',' << v[2];
	}

	void log(std::string const& line)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_log.push_back(line);
	}

	std::atomic<uint64_t> m_packets{0};
	std::atomic<uint64_t> m_lastPacketNs{0};
	std::atomic<bool> m_disconnected{false};
	std::atomic<int> m_lastError{(int)XRV_OK};
	std::mutex m_mutex;
	std::vector<std::string> m_log;
	std::vector<std::string> m_rows;
};

static volatile sig_atomic_t s_running = 1;
static void onSigint(int) { s_running = 0; }

// Usage: mti_example [port] [rate]   e.g. mti_example /dev/ttyUSB1 200
int main(int argc, char** argv)
{
	signal(SIGINT, onSigint);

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
	uint64_t lastSeenPacketNs = nowNs();
	bool stalled = false;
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

		uint64_t now = nowNs();

		// Backstop for transports that stop delivering data without reporting an
		// error: no packets for a while means something is wrong with the link.
		uint64_t packetNs = monitor.lastPacketNs();
		if (packetNs != 0)
			lastSeenPacketNs = packetNs;
		if (now - lastSeenPacketNs > stallTimeout)
		{
			if (!stalled)
			{
				stalled = true;
				std::cout << std::fixed << std::setprecision(3)
						  << "[" << uptime() << "s] WARNING: no data for "
						  << (double)(now - lastSeenPacketNs) / 1e9
						  << " s - sensor may be disconnected." << std::endl;
			}
		}
		else if (stalled)
		{
			stalled = false;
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
