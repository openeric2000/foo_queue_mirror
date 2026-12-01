#include "stdafx.h"
#include "config.h"
#include <functional>
#include <vector>

DECLARE_COMPONENT_VERSION("Queue Mirror", "1.3.3",
	"Mirrors the playback queue into a regular playlist that you create yourself.\n"
	"By default it uses the queue playlist of the Nocturne theme (named \"Queue\" in the English edition, or the Traditional Chinese name used by the Chinese edition); enter another name in Preferences > Tools > Queue Mirror.\n"
	"Sync is queue -> playlist. Deleting items in the playlist also removes them from the queue;\n"
	"other edits (reorder, add) are not written back and will be reverted on the next sync.");

VALIDATE_COMPONENT_FILENAME("foo_queue_mirror.dll");

FOOBAR2000_IMPLEMENT_CFG_VAR_DOWNGRADE;

namespace {
	bool g_syncing = false;
	bool g_pending = false;

	bool sameHandles(const metadb_handle_list& a, const metadb_handle_list& b) {
		if (a.get_size() != b.get_size()) return false;
		for (size_t i = 0; i < a.get_size(); ++i) {
			if (a[i] != b[i]) return false;
		}
		return true;
	}

	// fb2k 已經收到播放指令、還沒開檔的這段時間不要動對應清單：從對應清單雙擊佇列裡的歌時，
	// 這時清空重建清單，fb2k 要播的那一列就不在了，結果什麼都不播（2026-12-01 219 重現）。
	// 開始播（new_track）或停止時再補做一次同步。
	bool g_playbackStarting = false;
	bool g_syncDeferred = false;

	void syncNow() {
		if (g_syncing) return;
		if (g_playbackStarting) { g_syncDeferred = true; return; }
		const size_t idx = qpl::findMirrorPlaylist();
		if (idx == SIZE_MAX) return;

		auto pm = playlist_manager::get();
		if (pm->playlist_lock_is_present(idx)) return;

		pfc::list_t<t_playback_queue_item> queue;
		pm->queue_get_contents(queue);
		metadb_handle_list want;
		for (size_t i = 0; i < queue.get_size(); ++i) want.add_item(queue[i].m_handle);

		metadb_handle_list have;
		pm->playlist_get_all_items(idx, have);
		if (sameHandles(have, want)) return;

		g_syncing = true;
		pm->playlist_clear(idx);
		if (want.get_size() > 0) pm->playlist_add_items(idx, want, pfc::bit_array_false());
		g_syncing = false;
	}

	// 合併同一輪的多次通知，並避免在 callback 內直接改動播放清單
	void scheduleSync() {
		if (g_pending) return;
		g_pending = true;
		fb2k::inMainThread([] {
			g_pending = false;
			syncNow();
		});
	}

	// 佇列項目記的是「哪份清單的第幾首」。那份清單整份換掉（例如切到別的資料夾）之後，
	// 那個位置已經是別首歌，fb2k 輪到它或雙擊它時會把它當失效項目丟掉、什麼都不播（2026-12-01 主環境重現）。
	// 所以清單一有變動就檢查：位置對不上本人的項目，改成只記這首歌的佇列項目，順序不變。
	bool g_fixPending = false;
	bool g_fixing = false;

	bool isStale(playlist_manager* pm, const t_playback_queue_item& e) {
		if (e.m_playlist == pfc_infinite) return false;
		metadb_handle_ptr h;
		if (!pm->playlist_get_item_handle(h, e.m_playlist, e.m_item)) return true;
		return h != e.m_handle;
	}

	void fixStaleQueueNow() {
		auto pm = playlist_manager::get();
		pfc::list_t<t_playback_queue_item> queue;
		pm->queue_get_contents(queue);
		size_t stale = 0;
		for (size_t i = 0; i < queue.get_size(); ++i) {
			if (isStale(pm.get_ptr(), queue[i])) ++stale;
		}
		if (stale == 0) return;

		g_fixing = true;
		pm->queue_flush();
		for (size_t i = 0; i < queue.get_size(); ++i) {
			const auto& e = queue[i];
			if (isStale(pm.get_ptr(), e)) pm->queue_add_item(e.m_handle);
			else pm->queue_add_item_playlist(e.m_playlist, e.m_item);
		}
		g_fixing = false;
		FB2K_console_formatter() << "Queue Mirror: kept " << (uint32_t)stale << " queue item(s) whose playlist position changed";
	}

	void scheduleFixStale() {
		if (g_fixPending || g_fixing) return;
		g_fixPending = true;
		fb2k::inMainThread([] {
			g_fixPending = false;
			fixStaleQueueNow();
		});
	}

	class queue_cb : public playback_queue_callback {
	public:
		void on_changed(t_change_origin) override { scheduleSync(); }
	};
	FB2K_SERVICE_FACTORY(queue_cb);

	// 使用者建立或改名清單時也要同步，才不必等到下一次佇列變動
	class pl_watch : public playlist_callback_impl_base {
	public:
		pl_watch() : playlist_callback_impl_base(flag_on_playlist_created | flag_on_playlist_renamed | flag_on_items_removing
			| flag_on_items_added | flag_on_items_reordered | flag_on_items_removed | flag_on_items_replaced
			| flag_on_playlists_reorder | flag_on_playlists_removed) {}
		void on_playlist_created(t_size, const char*, t_size) override { scheduleSync(); }
		void on_playlist_renamed(t_size, const char*, t_size) override { scheduleSync(); }

		// 清單內容或清單順序一變，佇列記的位置就可能對不上，延後到主執行緒檢查（callback 內不能動佇列）
		void on_items_added(t_size, t_size, metadb_handle_list_cref, const bit_array&) override { scheduleFixStale(); }
		void on_items_reordered(t_size, const t_size*, t_size) override { scheduleFixStale(); }
		void on_items_removed(t_size, const bit_array&, t_size, t_size) override { scheduleFixStale(); }
		void on_items_replaced(t_size, const bit_array&, const pfc::list_base_const_t<t_on_items_replaced_entry>&) override { scheduleFixStale(); }
		void on_playlists_reorder(const t_size*, t_size) override { scheduleFixStale(); }
		void on_playlists_removed(const bit_array&, t_size, t_size) override { scheduleFixStale(); }

		// 使用者在映射清單中刪除曲目時，同步從真正的佇列移除
		void on_items_removing(t_size playlist, const bit_array& mask, t_size oldCount, t_size) override {
			if (g_syncing) return;
			const size_t idx = qpl::findMirrorPlaylist();
			if (idx == SIZE_MAX || playlist != idx) return;

			// callback 內不能直接動佇列，先記下要移除的位置，延後到主執行緒下一輪處理
			std::vector<size_t> removed;
			for (size_t i = 0; i < oldCount; ++i) {
				if (mask[i]) removed.push_back(i);
			}
			if (removed.empty()) return;

			fb2k::inMainThread([removed, oldCount] {
				auto pm = playlist_manager::get();
				// 清單與佇列不一致時位置無法對應，改用佇列重新同步，避免誤刪
				if (pm->queue_get_count() != oldCount) {
					FB2K_console_formatter() << "Queue Mirror: queue size changed, resyncing instead of removing";
					scheduleSync();
					return;
				}
				pfc::bit_array_bittable mask(oldCount);
				for (size_t i : removed) mask.set(i, true);
				pm->queue_remove_mask(mask);
				FB2K_console_formatter() << "Queue Mirror: removed " << (uint32_t)removed.size() << " item(s) from the queue";
			});
		}
	};

	class play_watch : public play_callback_impl_base {
	public:
		play_watch() : play_callback_impl_base(flag_on_playback_starting | flag_on_playback_new_track | flag_on_playback_stop) {}
		void on_playback_starting(play_control::t_track_command, bool) override { g_playbackStarting = true; }
		void on_playback_new_track(metadb_handle_ptr) override { startFinished(); }
		void on_playback_stop(play_control::t_stop_reason) override { startFinished(); }
	private:
		static void startFinished() {
			g_playbackStarting = false;
			if (g_syncDeferred) {
				g_syncDeferred = false;
				FB2K_console_formatter() << "Queue Mirror: synced after playback start";
				scheduleSync();
			}
		}
	};

	class lifecycle : public initquit {
	public:
		void on_init() override {
			m_watch = std::make_unique<pl_watch>();
			m_play = std::make_unique<play_watch>();
			scheduleSync();
		}
		void on_quit() override { m_play.reset(); m_watch.reset(); }
	private:
		std::unique_ptr<pl_watch> m_watch;
		std::unique_ptr<play_watch> m_play;
	};
	FB2K_SERVICE_FACTORY(lifecycle);
}

void qpl::requestSync() { scheduleSync(); }
