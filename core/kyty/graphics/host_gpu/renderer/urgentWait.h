#pragma once

namespace Libs::Graphics {

struct UrgentWaitHooks {
	void* context = nullptr;
	bool (*has_pending)(void* context) noexcept = nullptr;
	void (*run)(void* context) = nullptr;
};

class ScopedUrgentWaitHooks {
public:
	explicit ScopedUrgentWaitHooks(UrgentWaitHooks hooks) noexcept;
	~ScopedUrgentWaitHooks() noexcept;
	ScopedUrgentWaitHooks(const ScopedUrgentWaitHooks&)            = delete;
	ScopedUrgentWaitHooks& operator=(const ScopedUrgentWaitHooks&) = delete;

private:
	UrgentWaitHooks m_previous {};
};

class ScopedInUrgentCommands {
public:
	ScopedInUrgentCommands() noexcept;
	~ScopedInUrgentCommands() noexcept;
	ScopedInUrgentCommands(const ScopedInUrgentCommands&)            = delete;
	ScopedInUrgentCommands& operator=(const ScopedInUrgentCommands&) = delete;

private:
	bool m_previous = false;
};

class UrgentWaitScope {
public:
	UrgentWaitScope() noexcept;
	~UrgentWaitScope() noexcept;
	UrgentWaitScope(const UrgentWaitScope&)            = delete;
	UrgentWaitScope& operator=(const UrgentWaitScope&) = delete;

private:
	bool m_active = false;
};

[[nodiscard]] bool CanRunUrgentWhileWaiting() noexcept;
[[nodiscard]] bool HasUrgentCommandsPending() noexcept;
[[nodiscard]] bool InUrgentCommands() noexcept;
void               RunUrgentCommandsWhileWaiting();

}
