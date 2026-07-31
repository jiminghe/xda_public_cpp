// Minimal MTi data-rate test: no device configuration, just connect and measure
// how fast packets actually arrive, using a high-resolution monotonic clock
// (clock_gettime(CLOCK_MONOTONIC_RAW) - the Linux equivalent of mach_absolute_time()).

#include <xscontroller/xscontrol_def.h>
#include <xscontroller/xsdevice_def.h>
#include <xscontroller/xsscanner.h>
#include <xscontroller/xscallback.h>
#include <xscommon/journaller.h>
#include <xstypes/xsdatapacket.h>
#include <xstypes/xstime.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <iostream>

// Required by xspublic
Journaller* gJournal = 0;

// High-accuracy monotonic timestamp in nanoseconds.
static uint64_t nowNs()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Counts packets/bytes on the device's data thread, so nothing is lost to buffering.
class RateCounter : public XsCallback
{
public:
	uint64_t packets() const { return m_packets; }
	uint64_t bytes() const { return m_bytes; }

protected:
	void onLiveDataAvailable(XsDevice*, const XsDataPacket* packet) override
	{
		m_packets.fetch_add(1, std::memory_order_relaxed);
		m_bytes.fetch_add(packet->toMessage().getTotalMessageSize(), std::memory_order_relaxed);
	}

private:
	std::atomic<uint64_t> m_packets{0};
	std::atomic<uint64_t> m_bytes{0};
};

static volatile sig_atomic_t s_running = 1;
static void onSigint(int) { s_running = 0; }

// Usage: mti_example [port]   e.g. mti_example /dev/ttyUSB1
int main(int argc, char** argv)
{
	signal(SIGINT, onSigint);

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

	RateCounter counter;
	device->addCallbackHandler(&counter);

	// No output configuration: use whatever is already stored in the device.
	if (!device->gotoMeasurement())
	{
		std::cout << "Could not put device into measurement mode." << std::endl;
		control->closePort(portInfo.portName().toStdString());
		control->destruct();
		return -1;
	}

	std::cout << "Measuring data rate (Ctrl-C to stop)..." << std::endl;

	const uint64_t interval = 1000000000ull;	// 1 second
	uint64_t lastTime = nowNs();
	uint64_t lastPackets = counter.packets();
	uint64_t lastBytes = counter.bytes();

	while (s_running)
	{
		XsTime::msleep(10);

		uint64_t now = nowNs();
		uint64_t elapsed = now - lastTime;
		if (elapsed < interval)
			continue;

		uint64_t packets = counter.packets();
		uint64_t bytes = counter.bytes();

		double seconds = (double)elapsed / 1e9;
		double hz = (double)(packets - lastPackets) / seconds;
		double kbps = (double)(bytes - lastBytes) / seconds / 1024.0;

		std::cout << std::fixed << std::setprecision(2)
				  << "rate: " << hz << " Hz, " << kbps << " kB/s"
				  << " (" << (packets - lastPackets) << " packets in " << seconds << " s)"
				  << std::endl;

		lastTime = now;
		lastPackets = packets;
		lastBytes = bytes;
	}

	std::cout << "\nStopping..." << std::endl;
	device->removeCallbackHandler(&counter);
	device->gotoConfig();
	control->closePort(portInfo.portName().toStdString());
	control->destruct();
	return 0;
}
