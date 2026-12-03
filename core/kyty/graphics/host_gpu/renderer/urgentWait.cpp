#include "graphics/host_gpu/renderer/urgentWait.h"

#include <cstdint>
#include <utility>

namespace Libs::Graphics {

namespace {

thread_local UrgentWaitHooks g_urgent_hooks {};
thread_local bool            g_in_urgent_commands = false;
thread_local uint32_t        g_urgent_wait_depth  = 0;

}

ScopedUrgentWaitHooks::ScopedUrgentWaitHooks(UrgentWaitHooks hooks) noexcept : m_previous(g_urgent_hooks) {
	g_urgent_hooks = hooks;
}

ScopedUrgentWaitHooks::~ScopedUrgentWaitHooks() noexcept {
	g_urgent_hooks = m_previous;
}

ScopedInUrgentCommands::ScopedInUrgentCommands() noexcept : m_previous(std::exchange(g_in_urgent_commands, true)) {}

ScopedInUrgentCommands::~ScopedInUrgentCommands() noexcept {
	g_in_urgent_commands = m_previous;
}

UrgentWaitScope::UrgentWaitScope() noexcept {
	if (g_urgent_hooks.run != nullptr && !g_in_urgent_commands) {
		++g_urgent_wait_depth;
		m_active = true;
	}
}

UrgentWaitScope::~UrgentWaitScope() noexcept {
	if (m_active) {
		--g_urgent_wait_depth;
	}
}

bool CanRunUrgentWhileWaiting() noexcept {
	return g_urgent_hooks.run != nullptr && !g_in_urgent_commands && g_urgent_wait_depth != 0;
}

bool HasUrgentCommandsPending() noexcept {
	return g_urgent_hooks.has_pending != nullptr && g_urgent_hooks.has_pending(g_urgent_hooks.context);
}

bool InUrgentCommands() noexcept {
	return g_in_urgent_commands;
}

void RunUrgentCommandsWhileWaiting() {
	if (g_urgent_hooks.run != nullptr) {
		g_urgent_hooks.run(g_urgent_hooks.context);
	}
}

}
