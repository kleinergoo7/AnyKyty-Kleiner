#pragma once

#include "loader/systemContent.h"

#include <string>

namespace Loader::Game6Title {
inline bool IsSupportedGame() {
	static const bool supported = [] {
		std::string title;
		return SystemContentParamSfoGetString("TITLE_ID", &title) &&
		       (title == "GAME00000" || title == "GAME00000" || title == "GAME00000");
	}();
	return supported;
}
}
