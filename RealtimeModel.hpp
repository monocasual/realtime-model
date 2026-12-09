#pragma once

#include "ChangeNotifier.hpp"
#include "RealtimeValue.hpp"
#include "Writer.hpp"
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <utility>

/* RealtimeModel
Owns all shared state for the audio engine: Document (project structure),
Assets (audio files, plugins), and Parameters (things like the playhead).
It is the only way any thread should touch them. Nobody outside this class
holds a copy or a reference to that state directly.

Two threads use this differently:
  - The Real-Time Audio thread calls read() once per callback to get a
    snapshot, and getParameters() (via that snapshot) to update things
    like the playhead directly. It never blocks and never waits on anyone.
  - Every other thread (GUI, MIDI, workers) calls writeDocument(),
    writeAssets(), or writeDocumentAndAssets() to request a change. These
    changes are queued and applied, one at a time, on a single dedicated
    writer thread. Never directly and never on the calling thread.

Document and Assets are published together in one set of three slots. Each
read sees a matching pair, even while the writer adds or removes assets.
The three write methods indicate which parts an edit changes.

The GUI checks documentChanges and assetsChanges (usually from its existing
timer) by calling take(), then obtains the latest matching pair through
getSnapshot(). Parameters remain live rather than part of that snapshot.

Expectations:
  - read() is for the Real-Time Audio thread only, once per callback.
    Don't call it from anywhere else and don't hold on to what it
    returns past that one callback;
  - writeDocument()/writeAssets()/writeDocumentAndAssets() are for every
    other thread. Never call these from the Real-Time Audio thread.
    They queue work, they don't apply it immediately;
  - Changes that add or remove a referenced asset and update Document must use
    writeDocumentAndAssets() (or load(), for loading a whole project);
  - The Assets class must make use of the RealtimeAssetMap to hold its data,
    see the RealtimeAssetMap.hpp header for more information.  */

namespace mcl
{
template <typename Document, typename Assets, typename Parameters>
class RealtimeModel
{
	struct State
	{
		Document document;
		Assets   assets;
	};

public:
	/* RealtimeReadLock
	A short-lived, per-callback bundle of the current Document, Assets, and
	Parameters. Document/Assets are snapshots valid until the next call to
	read(): don't hold on to them past that. Parameters is a live reference to
	the one instance, always current. */

	class RealtimeReadLock
	{
	public:
		RealtimeReadLock(const Document& d, const Assets& a, const Parameters& p)
		: m_document(d)
		, m_assets(a)
		, m_parameters(p)
		{
		}

		const Document&   getDocument() const { return m_document; }
		const Assets&     getAssets() const { return m_assets; }
		const Parameters& getParameters() const { return m_parameters; }

	private:
		const Document&   m_document;
		const Assets&     m_assets;
		const Parameters& m_parameters;
	};

	/* Snapshot
	Owns Document and Assets snapshots and references the live Parameters.
	The model must outlive the Snapshot. For non-realtime threads only. */

	class Snapshot
	{
	public:
		const Document&   getDocument() const { return m_state->document; }
		const Assets&     getAssets() const { return m_state->assets; }
		const Parameters& getParameters() const { return m_parameters; }

	private:
		friend class RealtimeModel;

		Snapshot(std::shared_ptr<const State> state, const Parameters& parameters)
		: m_state(std::move(state))
		, m_parameters(parameters)
		{
		}

		std::shared_ptr<const State> m_state;
		const Parameters&            m_parameters;
	};

	/* RealtimeModel */

	RealtimeModel()
	: m_state(State{})
	, m_snapshot(std::make_shared<const State>(m_state.getLastPublished()))
	{
		m_writer.start();
	}

	~RealtimeModel() { m_writer.stop(); }

	RealtimeModel(const RealtimeModel&)            = delete;
	RealtimeModel& operator=(const RealtimeModel&) = delete;

	/* writeDocument()
	Call from any non-realtime thread (GUI, MIDI, workers), for edits that
	only touch Document (new channels, mute, reorder, ...). The 'type' parameter
	tells the GUI, via documentChanges, whether it needs to rebuild (HARD) or just
	refresh (SOFT); use NONE if the GUI doesn't need to know at all. */

	void writeDocument(SwapType type, std::function<void(Document&)> f)
	{
		m_writer.push([this, type, f = std::move(f)]()
		{
			m_state.write([&](State& state)
			{ f(state.document); });
			publishSnapshot();
			documentChanges.notify(type);
		});
	}

	/* writeAssets()
	Call from any thread non-realtime thread (GUI, MIDI, workers), for edits
	that only touch Assets (load/unload a file, swap a plugin instance, ...)
	without changing the Document. */

	void writeAssets(SwapType type, std::function<void(Assets&)> f)
	{
		m_writer.push([this, type, f = std::move(f)]()
		{
			m_state.write([&](State& state)
			{ f(state.assets); });
			publishSnapshot();
			assetsChanges.notify(type);
		});
	}

	/* writeDocumentAndAssets()
	Call from any non-realtime thread for changes to Document and Assets in one
	transaction. Both parts are published together and both change notifiers are
	notified. */

	void writeDocumentAndAssets(SwapType type, std::function<void(Document&, Assets&)> f)
	{
		m_writer.push([this, type, f = std::move(f)]()
		{
			m_state.write([&](State& state)
			{ f(state.document, state.assets); });
			publishSnapshot();
			documentChanges.notify(type);
			assetsChanges.notify(type);
		});
	}

	/* clearAssets()
	Replaces Assets with a default one in all internal buffers and the current
	snapshot. Previously acquired snapshots may still retain old assets. Call
	only when the Real-Time Audio thread is stopped and the writer is idle. */

	void clearAssets()
	{
		State state = m_state.getLastPublished();
		state.assets = Assets{};
		m_state.reset(state);
		publishSnapshot();
	}

	/* read()
	Call ONLY from the Real-Time Audio thread. */

	RealtimeReadLock read()
	{
		const State& state = m_state.read();
		return RealtimeReadLock(state.document, state.assets, m_parameters);
	}

	/* load()
	Helper function for loading a new document + asset combo, used when
	you need to load new data e.g. read from disk. Always a HARD change. */

	void load(Document&& document, Assets&& assets)
	{
		writeDocumentAndAssets(SwapType::HARD,
		    [d = std::move(document), a = std::move(assets)](Document& doc, Assets& ass) mutable
		{
			ass = std::move(a);
			doc = std::move(d);
		});
	}

	/* flush()
	Blocks until all the writes requested so far have been applied, so a read
	right after it sees the latest data. Never call it from the realtime  thread,
	nor from inside a write callback.
	E. g.
	    model.writeDocument(...);
	    model.flush();
	    model.getSnapshot(); // <- this is the most up-to-date version. */

	void flush()
	{
		/* A promise is a one-shot signal between threads: one thread completes
		it, another waits for it. Let's use it here so the caller can wait for
		the writer thread. */
		std::promise<void> p;
		auto               f = p.get_future();

		/* Then we queue a command that just completes the promise. The writer
		thread runs queued commands in order, so by the time it runs this one,
		all earlier writes are done. Nothing is executed here; it only runs on
		the writer thread. */
		m_writer.push([&p]()
		{ p.set_value(); });

		/* Block until the promise is completed. */
		f.wait();
	}

	/* getParameters()
	Direct and unqueued access to Parameters for any non-realtime thread
	(GUI, MIDI, ...). Same object RealtimeReadLock::getParameters() refers to. */

	const Parameters& getParameters() const { return m_parameters; }

	/* getSnapshot()
	For non-realtime threads only. Document and Assets come from the same
	publication; Parameters remain live. */

	Snapshot getSnapshot() const
	{
		std::lock_guard lock(m_snapshotMutex);
		return Snapshot(m_snapshot, m_parameters);
	}

	/* ChangeNotifier
	The GUI's notification channels. See ChangeNotifier.hpp comments. */

	ChangeNotifier<Document> documentChanges;
	ChangeNotifier<Assets>   assetsChanges;

private:
	void publishSnapshot()
	{
		auto snapshot = std::make_shared<const State>(m_state.getLastPublished());
		std::lock_guard lock(m_snapshotMutex);
		m_snapshot = std::move(snapshot);
	}

	RealtimeValue<State>         m_state;
	mutable std::mutex           m_snapshotMutex;
	std::shared_ptr<const State> m_snapshot;
	Parameters                   m_parameters;
	Writer                       m_writer;
};
} // namespace mcl