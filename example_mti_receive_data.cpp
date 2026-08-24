
//  Copyright (c) 2003-2024 Movella Technologies B.V. or subsidiaries worldwide.
//  All rights reserved.
//
//  Redistribution and use in source and binary forms, with or without modification,
//  are permitted provided that the following conditions are met:
//
//  1.	Redistributions of source code must retain the above copyright notice,
//  	this list of conditions, and the following disclaimer.
//
//  2.	Redistributions in binary form must reproduce the above copyright notice,
//  	this list of conditions, and the following disclaimer in the documentation
//  	and/or other materials provided with the distribution.
//
//  3.	Neither the names of the copyright holders nor the names of their contributors
//  	may be used to endorse or promote products derived from this software without
//  	specific prior written permission.
//
//  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY
//  EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
//  MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
//  THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
//  SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
//  OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
//  HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY OR
//  TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
//  SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.THE LAWS OF THE NETHERLANDS
//  SHALL BE EXCLUSIVELY APPLICABLE AND ANY DISPUTES SHALL BE FINALLY SETTLED UNDER THE RULES
//  OF ARBITRATION OF THE INTERNATIONAL CHAMBER OF COMMERCE IN THE HAGUE BY ONE OR MORE
//  ARBITRATORS APPOINTED IN ACCORDANCE WITH SAID RULES.
//

//--------------------------------------------------------------------------------
// Public Xsens device API C++ example MTi receive data.
//--------------------------------------------------------------------------------
#include <xscontroller/xscontrol_def.h>
#include <xscontroller/xsdevice_def.h>
#include <xscontroller/xsscanner.h>
#include <xstypes/xsoutputconfigurationarray.h>
#include <xstypes/xsdatapacket.h>
#include <xstypes/xstime.h>
#include <xstypes/xsmath.h>
#include <xscommon/xsens_mutex.h>

#include <cmath>
#include <csignal>
#include <cstring>
#include <ctime>
#include <iostream>
#include <iomanip>
#include <list>
#include <string>

Journaller* gJournal = 0;

using namespace std;

// Output rate (Hz) of the periodic data in the output configuration. It is also used as the
// fallback rate for the conversion of the SDI data (dq/dv) into a rate of turn and an
// acceleration, when the rate of the dq/dv output cannot be read back from the device.
static const int OUTPUT_RATE = 100;

// Set by the SIGINT (CTRL+C) handler to leave the main loop.
namespace
{
	volatile sig_atomic_t s_stopRequested = 0;
}

static void onSigInt(int)
{
	s_stopRequested = 1;
}

//! \brief The supported output configurations, selected with --mode/-m
enum OutputMode
{
	OM_NoConfig,		//!< Keep the output configuration that is already in the device
	OM_OnboardQuat,		//!< Onboard orientation as quaternion + calibrated inertial data
	OM_OnboardEuler,	//!< Onboard orientation as euler angles + calibrated inertial data
	OM_Xda,				//!< SDI data (dq/dv) only, orientation is computed by this example
	OM_FullQuat,		//!< Onboard orientation as quaternion + calibrated inertial data + SDI data
	OM_FullEuler		//!< Onboard orientation as euler angles + calibrated inertial data + SDI data
};

static const struct
{
	const char* name;
	OutputMode mode;
}
MODE_NAMES[] =
{
	{ "no_config", OM_NoConfig },
	{ "onboard_quat", OM_OnboardQuat },
	{ "onboard_euler", OM_OnboardEuler },
	{ "xda", OM_Xda },
	{ "full_quat", OM_FullQuat },
	{ "full_euler", OM_FullEuler }
};

static const size_t MODE_COUNT = sizeof(MODE_NAMES) / sizeof(MODE_NAMES[0]);

//! \brief Returns the name of output mode \a mode
static const char* modeName(OutputMode mode)
{
	for (size_t i = 0; i < MODE_COUNT; ++i)
	{
		if (MODE_NAMES[i].mode == mode)
			return MODE_NAMES[i].name;
	}
	return "unknown";
}

/*! \brief Convert the name of an output mode into an OutputMode
	\param name The name as it is passed on the command line
	\param mode The output mode, only written when \a name is a known mode
	\returns true when \a name is a known mode
*/
static bool parseMode(string const& name, OutputMode& mode)
{
	for (size_t i = 0; i < MODE_COUNT; ++i)
	{
		if (name == MODE_NAMES[i].name)
		{
			mode = MODE_NAMES[i].mode;
			return true;
		}
	}
	return false;
}

//! \brief Print the command line options
static void printUsage(const char* executable)
{
	cout << "Usage: " << executable << " [--mode|-m MODE]\n"
		<< "\n"
		<< "  -m, --mode MODE  Output configuration to use, one of:\n"
		<< "                     no_config     (default) do not configure the device, use the output\n"
		<< "                                   configuration that is already in the device\n"
		<< "                     onboard_quat  packet counter, sample time fine, quaternion,\n"
		<< "                                   acceleration, rate of turn, magnetic field, temperature,\n"
		<< "                                   status word\n"
		<< "                     onboard_euler same as onboard_quat, with euler angles instead of\n"
		<< "                                   the quaternion\n"
		<< "                     xda           packet counter, sample time fine, dq, dv, magnetic field,\n"
		<< "                                   temperature, status word\n"
		<< "                     full_quat     onboard_quat plus dq and dv\n"
		<< "                     full_euler    onboard_euler plus dq and dv\n"
		<< "  -h, --help       Print this help\n"
		<< endl;
}

/*! \brief Compose the output configuration of an output mode
	\param mode The output mode to configure
	\returns The output configuration to send to the device
*/
static XsOutputConfigurationArray createOutputConfiguration(OutputMode mode)
{
	bool useQuaternion = (mode == OM_OnboardQuat || mode == OM_FullQuat);
	bool useEuler = (mode == OM_OnboardEuler || mode == OM_FullEuler);
	bool useSdi = (mode == OM_Xda || mode == OM_FullQuat || mode == OM_FullEuler);

	XsOutputConfigurationArray configArray;
	configArray.push_back(XsOutputConfiguration(XDI_PacketCounter, 0));
	configArray.push_back(XsOutputConfiguration(XDI_SampleTimeFine, 0));

	if (useQuaternion)
		configArray.push_back(XsOutputConfiguration(XDI_Quaternion, OUTPUT_RATE));
	if (useEuler)
		configArray.push_back(XsOutputConfiguration(XDI_EulerAngles, OUTPUT_RATE));

	if (useQuaternion || useEuler)
	{
		configArray.push_back(XsOutputConfiguration(XDI_Acceleration, OUTPUT_RATE));
		configArray.push_back(XsOutputConfiguration(XDI_RateOfTurn, OUTPUT_RATE));
	}

	if (useSdi)
	{
		configArray.push_back(XsOutputConfiguration(XDI_DeltaQ, OUTPUT_RATE));
		configArray.push_back(XsOutputConfiguration(XDI_DeltaV, OUTPUT_RATE));
	}

	configArray.push_back(XsOutputConfiguration(XDI_MagneticField, OUTPUT_RATE));
	configArray.push_back(XsOutputConfiguration(XDI_Temperature, OUTPUT_RATE));
	configArray.push_back(XsOutputConfiguration(XDI_StatusWord, 0));

	return configArray;
}

/*! \brief Look up the rate at which the device outputs its SDI data (dq/dv)
	\param configArray The output configuration of the device
	\param fallback The rate to return when the configuration contains no dq or dv
	\returns The configured rate [Hz] of the dq/dv output
	\note The rate is needed to convert dq and dv into a rate of turn and an acceleration. In
	the no_config mode the configuration of the device is unknown beforehand, so it is read
	back from the device instead of assumed.
*/
static int sdiRateOfConfiguration(XsOutputConfigurationArray const& configArray, int fallback)
{
	for (XsSize i = 0; i < configArray.size(); ++i)
	{
		XsDataIdentifier id = (XsDataIdentifier)(configArray[i].m_dataIdentifier & XDI_FullTypeMask);
		if ((id == XDI_DeltaQ || id == XDI_DeltaV) && configArray[i].m_frequency > 0)
			return configArray[i].m_frequency;
	}
	return fallback;
}

/*! \brief Convert an orientation increment (dq) into a rate of turn.
	\param dq The orientation increment over one sample interval
	\param rate The sample rate in Hz
	\returns The rate of turn [rad/s] around the x, y and z axes
*/
static XsVector3 rateOfTurnFromDeltaQ(XsQuaternion const& dq, double rate)
{
	double vecNorm = sqrt(dq.x() * dq.x() + dq.y() * dq.y() + dq.z() * dq.z());
	// A quaternion and its negation describe the same rotation, use the one with w >= 0
	double sign = (dq.w() < 0) ? -1.0 : 1.0;
	double angle = 2.0 * atan2(vecNorm, sign * dq.w());
	double scale = (vecNorm > 1e-12) ? (sign * angle / vecNorm) * rate : 0.0;

	XsVector3 gyr;
	gyr[0] = dq.x() * scale;
	gyr[1] = dq.y() * scale;
	gyr[2] = dq.z() * scale;
	return gyr;
}

/*! \brief Compose the name of the log file of a device.
	\param device The device that will be recorded
	\returns A file name of the form YYMMDD_HHMMSS_{PRODUCT_NAME}_{DEVICE_ID}.mtb, using the
	local time at the moment of the call
*/
static string createLogFileName(XsDevice* device)
{
	char timestamp[16] = { 0 };
	time_t now = time(0);
	struct tm localTime;
#ifdef _WIN32
	localtime_s(&localTime, &now);
#else
	localtime_r(&now, &localTime);
#endif
	strftime(timestamp, sizeof(timestamp), "%y%m%d_%H%M%S", &localTime);

	string productName = device->productCode().toStdString();

	// Remove the padding that the product code may contain
	size_t first = productName.find_first_not_of(" \t");
	size_t last = productName.find_last_not_of(" \t");
	if (first == string::npos)
		productName = "unknown";
	else
		productName = productName.substr(first, last - first + 1);

	// Replace the characters that are not allowed in a file name
	for (size_t i = 0; i < productName.size(); ++i)
	{
		if (strchr("\\/:*?\"<>|", productName[i]) != 0)
			productName[i] = '_';
	}

	return string(timestamp) + "_" + productName + "_" + device->deviceId().toString().toStdString() + ".mtb";
}

class CallbackHandler : public XsCallback
{
public:
	CallbackHandler(size_t maxBufferSize = 5)
		: m_maxNumberOfPacketsInBuffer(maxBufferSize)
		, m_numberOfPacketsInBuffer(0)
	{
	}

	virtual ~CallbackHandler() throw()
	{
	}

	bool packetAvailable() const
	{
		xsens::Lock locky(&m_mutex);
		return m_numberOfPacketsInBuffer > 0;
	}

	XsDataPacket getNextPacket()
	{
		assert(packetAvailable());
		xsens::Lock locky(&m_mutex);
		XsDataPacket oldestPacket(m_packetBuffer.front());
		m_packetBuffer.pop_front();
		--m_numberOfPacketsInBuffer;
		return oldestPacket;
	}

protected:
	void onLiveDataAvailable(XsDevice*, const XsDataPacket* packet) override
	{
		xsens::Lock locky(&m_mutex);
		assert(packet != 0);
		while (m_numberOfPacketsInBuffer >= m_maxNumberOfPacketsInBuffer)
			(void)getNextPacket();

		m_packetBuffer.push_back(*packet);
		++m_numberOfPacketsInBuffer;
		assert(m_numberOfPacketsInBuffer <= m_maxNumberOfPacketsInBuffer);
	}
private:
	mutable xsens::Mutex m_mutex;

	size_t m_maxNumberOfPacketsInBuffer;
	size_t m_numberOfPacketsInBuffer;
	list<XsDataPacket> m_packetBuffer;
};

//--------------------------------------------------------------------------------
int main(int argc, char* argv[])
{
	OutputMode mode = OM_NoConfig;

	for (int i = 1; i < argc; ++i)
	{
		string arg = argv[i];
		string value;

		if (arg == "-h" || arg == "--help")
		{
			printUsage(argv[0]);
			return 0;
		}

		if (arg.compare(0, 7, "--mode=") == 0)
			value = arg.substr(7);
		else if (arg == "--mode" || arg == "-m")
		{
			if (i + 1 >= argc)
			{
				cout << "Missing value for " << arg << "." << endl;
				printUsage(argv[0]);
				return -1;
			}
			value = argv[++i];
		}
		else
		{
			cout << "Unknown option: " << arg << endl;
			printUsage(argv[0]);
			return -1;
		}

		if (!parseMode(value, mode))
		{
			cout << "Unknown mode: " << value << endl;
			printUsage(argv[0]);
			return -1;
		}
	}

	// Stop the main loop on CTRL+C instead of killing the process, so that the recording,
	// the log file and the port are closed properly.
	signal(SIGINT, onSigInt);

	cout << "Output mode: " << modeName(mode) << endl;

	cout << "Creating XsControl object..." << endl;
	XsControl* control = XsControl::construct();
	assert(control != 0);

	// Lambda function for error handling
	auto handleError = [=](string errorString)
	{
		control->destruct();
		cout << errorString << endl;
		cout << "Press [ENTER] to continue." << endl;
		cin.get();
		return -1;
	};

	cout << "Scanning for devices..." << endl;
	XsPortInfoArray portInfoArray = XsScanner::scanPorts();

	// Find an MTi device
	XsPortInfo mtPort;
	for (auto const &portInfo : portInfoArray)
	{
		if (portInfo.deviceId().isMti() || portInfo.deviceId().isMtig())
		{
			mtPort = portInfo;
			break;
		}
	}

	if (mtPort.empty())
		return handleError("No MTi device found. Aborting.");

	cout << "Found a device with ID: " << mtPort.deviceId().toString().toStdString() << " @ port: " << mtPort.portName().toStdString() << ", baudrate: " << mtPort.baudrate() << endl;

	cout << "Opening port..." << endl;
	if (!control->openPort(mtPort.portName().toStdString(), mtPort.baudrate()))
		return handleError("Could not open port. Aborting.");

	// Get the device object
	XsDevice* device = control->device(mtPort.deviceId());
	assert(device != 0);

	cout << "Device: " << device->productCode().toStdString() << ", with ID: " << device->deviceId().toString() << " opened." << endl;

	// Create and attach callback handler to device
	CallbackHandler callback;
	device->addCallbackHandler(&callback);

	// Put the device into configuration mode before configuring the device
	cout << "Putting device into configuration mode..." << endl;
	if (!device->gotoConfig())
		return handleError("Could not put device into configuration mode. Aborting.");

	cout << "Configuring the device..." << endl;

	// Important for Public XDA!
	// Call this function if you want to record a mtb file:
	device->readEmtsAndDeviceConfiguration();

	if (mode == OM_NoConfig)
		cout << "Keeping the output configuration that is already in the device." << endl;
	else
	{
		// Output configuration of the selected output mode
		XsOutputConfigurationArray configArray = createOutputConfiguration(mode);

		if (!device->setOutputConfiguration(configArray))
			return handleError("Could not configure MTi device. Aborting.");
	}

	// Read the output configuration back from the device, in the no_config mode it is not
	// known beforehand
	XsOutputConfigurationArray deviceConfig = device->outputConfiguration();
	cout << "Output configuration of the device:" << endl;
	for (XsSize i = 0; i < deviceConfig.size(); ++i)
	{
		cout << "  0x" << hex << setw(4) << setfill('0') << deviceConfig[i].m_dataIdentifier
			<< dec << setfill(' ') << " @ " << deviceConfig[i].m_frequency << " Hz" << endl;
	}

	// The rate of the dq/dv output is needed to convert them into a rate of turn and an
	// acceleration
	int sdiRate = sdiRateOfConfiguration(deviceConfig, OUTPUT_RATE);

	cout << "Creating a log file..." << endl;
	string logFileName = createLogFileName(device);
	if (device->createLogFile(logFileName) != XRV_OK)
		return handleError("Failed to create a log file. Aborting.");
	else
		cout << "Created a log file: " << logFileName.c_str() << endl;

	cout << "Putting device into measurement mode..." << endl;
	if (!device->gotoMeasurement())
		return handleError("Could not put device into measurement mode. Aborting.");

	cout << "Starting recording..." << endl;
	if (!device->startRecording())
		return handleError("Failed to start recording. Aborting.");

	cout << "\nMain loop. Recording data until [CTRL+C] is pressed." << endl;
	cout << string(79, '-') << endl;
	cout << "sampletimefine,roll,pitch,yaw,acc_x,acc_y,acc_z,gyr_x,gyr_y,gyr_z" << endl;

	// In the xda mode the device outputs orientation increments (dq) only, so the orientation
	// is obtained by integrating them here. It starts at identity (roll/pitch/yaw = 0) and is
	// not corrected by the accelerometer or the magnetometer, so it will drift over time.
	XsQuaternion orientation = XsQuaternion::identity();

	while (!s_stopRequested)
	{
		if (callback.packetAvailable())
		{
			// Retrieve a packet
			XsDataPacket packet = callback.getNextPacket();

			bool hasSdi = packet.containsSdiData();

			// Skip the packets that carry none of the data that is printed below, the first
			// packet after the start of the measurement can be such a packet
			if (packet.containsSampleTimeFine() &&
				(hasSdi || packet.containsOrientation() || packet.containsCalibratedAcceleration()))
			{
				uint32_t sampleTimeFine = packet.sampleTimeFine();

				XsSdiData sdi;
				if (hasSdi)
					sdi = packet.sdiData();

				// Use the orientation of the device when it is part of the output
				// configuration, integrate the orientation increments otherwise
				XsEuler euler;
				if (packet.containsOrientation())
					euler = packet.orientationEuler();
				else if (hasSdi)
				{
					orientation = orientation * sdi.orientationIncrement();
					orientation.normalize();
					euler = XsEuler(orientation);
				}

				// Same for the acceleration [m/s2]: dv is the velocity increment over one
				// sample interval [m/s], so the acceleration is dv times the sample rate
				XsVector3 acc = XsVector3::zero3();
				if (packet.containsCalibratedAcceleration())
					acc = packet.calibratedAcceleration();
				else if (hasSdi)
				{
					XsVector3 dv = sdi.velocityIncrement();
					for (int i = 0; i < 3; ++i)
						acc[i] = dv[i] * sdiRate;
				}

				// Same for the rate of turn, dq is the orientation increment over one sample
				// interval. Both are in rad/s and are converted to deg/s below.
				XsVector3 gyr = XsVector3::zero3();
				if (packet.containsCalibratedGyroscopeData())
					gyr = packet.calibratedGyroscopeData();
				else if (hasSdi)
					gyr = rateOfTurnFromDeltaQ(sdi.orientationIncrement(), sdiRate);

				cout << sampleTimeFine << fixed << setprecision(2)
					<< "," << euler.roll()
					<< "," << euler.pitch()
					<< "," << euler.yaw()
					<< "," << acc[0]
					<< "," << acc[1]
					<< "," << acc[2]
					<< "," << XsMath_rad2deg(gyr[0])
					<< "," << XsMath_rad2deg(gyr[1])
					<< "," << XsMath_rad2deg(gyr[2])
					<< "\n";
			}
		}
		XsTime::msleep(0);
	}
	cout << flush;
	cout << "\n" << string(79, '-') << "\n";
	cout << "[CTRL+C] pressed, stopping." << endl;

	cout << "Stopping recording..." << endl;
	if (!device->stopRecording())
		return handleError("Failed to stop recording. Aborting.");

	cout << "Closing log file..." << endl;
	if (!device->closeLogFile())
		return handleError("Failed to close log file. Aborting.");

	cout << "Closing port..." << endl;
	control->closePort(mtPort.portName().toStdString());

	cout << "Freeing XsControl object..." << endl;
	control->destruct();

	cout << "Successful exit." << endl;

	return 0;
}
