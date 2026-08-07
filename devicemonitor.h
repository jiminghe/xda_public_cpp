// Shared helpers for the MTi examples: monotonic host timing, XsResultValue
// formatting and the XsCallback that watches a device for data, errors and
// connection loss.

#ifndef DEVICEMONITOR_H
#define DEVICEMONITOR_H

#include <xscontroller/xsdevice_def.h>
#include <xscontroller/xscallback.h>
#include <xscontroller/xsconnectivitystate.h>
#include <xscontroller/xsdevicestate.h>
#include <xstypes/xsdatapacket.h>
#include <xstypes/xsresultvalue.h>

#include <sys/stat.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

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

// True while the serial port still exists in the filesystem.
//
// This is the one check that gives a definitive answer about an unplugged USB
// sensor: the /dev node disappears with the adapter. XDA cannot tell us, because
// on Linux a yanked port makes read() return 0 or EAGAIN, which serialinterface.cpp
// maps to XRV_TIMEOUT - and serialcommunicator.cpp only reports a disconnect for
// XRV_UNEXPECTED_DISCONNECT (which needs EIO). So a silent stall is all XDA sees.
static bool portExists(std::string const& portName)
{
	struct stat st;
	return stat(portName.c_str(), &st) == 0;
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

	// Turns per-packet CSV row building on or off. Off by default so callers that
	// only care about packet counts do not pay for the formatting.
	void setCsvEnabled(bool enabled) { m_csvEnabled.store(enabled, std::memory_order_relaxed); }

	// Lets the owner declare the link dead from outside the callbacks, for the cases
	// XDA does not report itself (see portExists above).
	void markDisconnected(std::string const& reason)
	{
		m_disconnected.store(true, std::memory_order_relaxed);
		log(reason);
	}

	// Clears the packet counters and the disconnect flag, for callers that measure
	// one stretch of streaming at a time. Errors already logged are kept.
	void resetCounters()
	{
		m_packets.store(0, std::memory_order_relaxed);
		m_lastPacketNs.store(0, std::memory_order_relaxed);
		m_disconnected.store(false, std::memory_order_relaxed);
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
		if (m_csvEnabled.load(std::memory_order_relaxed))
			buildRow(*packet, now);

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
	// One CSV row per packet: host_time,sampletimefine,roll,pitch,yaw,acc,gyr,mag,status.
	void buildRow(XsDataPacket const& packet, uint64_t now)
	{
		std::ostringstream row;

		// Sub-millisecond resolution is enough to time packet arrivals.
		row << std::fixed << std::setprecision(4) << (double)(now - s_startNs) / 1e9;

		row << ',';
		if (packet.containsSampleTimeFine())
			row << packet.sampleTimeFine();

		row << std::setprecision(2);
		if (packet.containsOrientation())
		{
			XsEuler e = packet.orientationEuler();
			row << ',' << e.roll() << ',' << e.pitch() << ',' << e.yaw();
		}
		else
			row << ",,,";

		appendVector(row, packet.containsCalibratedAcceleration() ? packet.calibratedAcceleration() : XsVector(), 2);
		// Rate of turn is in rad/s, so it needs an extra digit to stay meaningful.
		appendVector(row, packet.containsCalibratedGyroscopeData() ? packet.calibratedGyroscopeData() : XsVector(), 3);
		appendVector(row, packet.containsCalibratedMagneticField() ? packet.calibratedMagneticField() : XsVector(), 2);

		row << ',';
		if (packet.containsStatus())
			row << packet.status();

		std::lock_guard<std::mutex> lock(m_mutex);
		m_rows.push_back(row.str());
	}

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
	std::atomic<bool> m_csvEnabled{false};
	std::atomic<int> m_lastError{(int)XRV_OK};
	std::mutex m_mutex;
	std::vector<std::string> m_log;
	std::vector<std::string> m_rows;
};

#endif
