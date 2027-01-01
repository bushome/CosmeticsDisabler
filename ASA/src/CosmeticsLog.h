#pragma once

#include <Logger/SharedLog.h>
#include <fmt/format.h>

#include <utility>

#ifndef PROJECT_NAME
#define PROJECT_NAME "CosmeticsDisabler"
#endif

namespace CosmeticsLog
{
	using AsaApi::Logging::SharedLogLevel;
	using AsaApi::Logging::WriteSharedLog;

	template <class... Args>
	void Write(SharedLogLevel level, fmt::format_string<Args...> format, Args&&... args) noexcept
	{
		// Hooks and cleanup guards must stay safe if formatting fails.
		try
		{
			WriteSharedLog(level, PROJECT_NAME, fmt::format(format, std::forward<Args>(args)...));
		}
		catch (...)
		{
			WriteSharedLog(SharedLogLevel::Error, PROJECT_NAME, "Could not format a log message");
		}
	}

	template <class... Args>
	void Info(fmt::format_string<Args...> format, Args&&... args) noexcept
	{
		Write(SharedLogLevel::Info, format, std::forward<Args>(args)...);
	}

	template <class... Args>
	void Warning(fmt::format_string<Args...> format, Args&&... args) noexcept
	{
		Write(SharedLogLevel::Warning, format, std::forward<Args>(args)...);
	}

	template <class... Args>
	void Error(fmt::format_string<Args...> format, Args&&... args) noexcept
	{
		Write(SharedLogLevel::Error, format, std::forward<Args>(args)...);
	}
}
