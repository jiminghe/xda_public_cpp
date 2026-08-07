// Tees everything written to std::cout / std::cerr into a timestamped log file,
// so a run leaves both terminal output and a log_YYMMDD_HHMMSS.txt behind.

#ifndef LOGGER_H
#define LOGGER_H

#include <ctime>
#include <fstream>
#include <iostream>
#include <streambuf>
#include <string>

// Writes every character to two stream buffers. The second one (the log file) is
// flushed at every newline, so a run that dies unexpectedly still leaves every
// completed line on disk.
class TeeBuffer : public std::streambuf
{
public:
	TeeBuffer(std::streambuf* a, std::streambuf* b) : m_a(a), m_b(b) {}

protected:
	int overflow(int c) override
	{
		if (c == EOF)
			return !EOF;
		int ra = m_a->sputc((char)c);
		int rb = m_b->sputc((char)c);
		if (c == '\n')
			m_b->pubsync();
		return (ra == EOF || rb == EOF) ? EOF : c;
	}

	int sync() override
	{
		int ra = m_a->pubsync();
		int rb = m_b->pubsync();
		return (ra == 0 && rb == 0) ? 0 : -1;
	}

private:
	std::streambuf* m_a;
	std::streambuf* m_b;
};

// Redirects cout/cerr for its whole lifetime; restores them on destruction.
class TeeLogger
{
public:
	// Opened in append mode: an existing log of the same name is never truncated,
	// so nothing is lost if a run is restarted or killed.
	explicit TeeLogger(std::string const& prefix = "log")
		: m_name(makeFileName(prefix))
		, m_file(m_name.c_str(), std::ios::out | std::ios::app)
		, m_outTee(std::cout.rdbuf(), m_file.rdbuf())
		, m_errTee(std::cerr.rdbuf(), m_file.rdbuf())
		, m_oldOut(nullptr)
		, m_oldErr(nullptr)
	{
		if (!m_file.is_open())
		{
			std::cerr << "WARNING: could not open log file " << m_name
					  << ", logging to the terminal only." << std::endl;
			return;
		}
		m_oldOut = std::cout.rdbuf(&m_outTee);
		m_oldErr = std::cerr.rdbuf(&m_errTee);
	}

	~TeeLogger()
	{
		std::cout.flush();
		std::cerr.flush();
		if (m_oldOut)
			std::cout.rdbuf(m_oldOut);
		if (m_oldErr)
			std::cerr.rdbuf(m_oldErr);
	}

	//! \brief The name of the log file being written
	std::string const& fileName() const { return m_name; }

	TeeLogger(TeeLogger const&) = delete;
	TeeLogger& operator=(TeeLogger const&) = delete;

private:
	// "log_260806_224200.txt", from local time.
	static std::string makeFileName(std::string const& prefix)
	{
		time_t now = time(nullptr);
		struct tm tmBuf;
		localtime_r(&now, &tmBuf);
		char stamp[32];
		strftime(stamp, sizeof(stamp), "_%y%m%d_%H%M%S.txt", &tmBuf);
		return prefix + stamp;
	}

	std::string m_name;
	std::ofstream m_file;
	TeeBuffer m_outTee;
	TeeBuffer m_errTee;
	std::streambuf* m_oldOut;
	std::streambuf* m_oldErr;
};

#endif
