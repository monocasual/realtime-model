#pragma once

#include <atomic>
#include <cstdint>

namespace mcl
{
template <typename Document, typename Assets, typename Parameters>
class RealtimeModel;

/* SwapType
Type of Document/Assets change, decided by whoever calls a write method:
    HARD: the structure changed (e.g. a new channel) - the GUI must rebuild;
    SOFT: a property changed (e.g. volume) - the GUI can just refresh;
    NONE: something changed but the GUI doesn't need to know. */
enum class SwapType
{
	HARD,
	SOFT,
	NONE
};

/* ChangeNotifier
Tells the GUI that something changed. The Writer thread calls notify() after
publishing a change; the GUI thread later calls take() (typically from an existing
polling timer). Obtain the current state from RealtimeModel::getSnapshot(). */

template <typename T>
class ChangeNotifier
{
	template <typename Document, typename Assets, typename Parameters>
	friend class RealtimeModel;

public:
	/* take
	Call ONLY from the GUI thread. Returns what kind of change occured since
	the last take(), or a default state (NONE) if nothing did. */

	SwapType take()
	{
		const std::uint8_t bits = m_bits.exchange(0, std::memory_order_acquire);
		if (bits == 0)
			return SwapType::NONE; // nothing changed: no lock taken

		return (bits & HARD) ? SwapType::HARD : SwapType::SOFT;
	}

private:
	/* notify()
	Call ONLY from the Writer thread. */

	void notify(SwapType type)
	{
		if (type == SwapType::NONE)
			return;

		m_bits.fetch_or(type == SwapType::HARD ? HARD : SOFT, std::memory_order_release);
	}

	static constexpr std::uint8_t SOFT = 1;
	static constexpr std::uint8_t HARD = 2;

	std::atomic<std::uint8_t> m_bits{0};
};
} // namespace mcl