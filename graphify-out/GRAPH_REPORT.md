# Graph Report - cdplayer  (2026-12-30)

## Corpus Check
- 130 files · ~132,047 words
- Verdict: corpus is large enough that graph structure adds value.
- Unclassified: 29 file(s) not represented in the graph (top: (none) 7, .service 4, .xml 2)

## Summary
- 1700 nodes · 3747 edges · 89 communities (52 shown, 37 thin omitted)
- Extraction: 95% EXTRACTED · 5% INFERRED · 0% AMBIGUOUS · INFERRED: 180 edges (avg confidence: 0.85)
- Token cost: 0 input · 0 output

## Community Hubs (Navigation)
- HTTP Server & Audio Routing
- FLAC Ripper & NFS Pipeline
- Bluetooth BlueZ & Playback Control
- Touch Panel Core & Threading
- Native C CDDA Engine
- Web UI Controller (app.js)
- MusicBrainz & Cover Enrichment
- Linux PC Audio Sender (Pulse/PipeWire)
- Touch Panel Actions & Hit Targets
- PC Audio TCP/UDP 4010 Control
- Android RTP Audio Streamer
- Touch Panel Contraportada Renderer
- Android Media Session Service
- Windows PC Audio Sender (WASAPI)
- Native C PC Audio ALSA Engine
- Better Lyrics & LLM Translation
- PlayerState & BT Clock
- Android Compose Main Screen
- Touch Panel PlayerData State
- Touch Panel Modals & Previews
- Touch Panel Rip UI State
- PC Audio Protocol & ADPCM4 Codec
- CDDA Rust FFI Bindings
- Optical Monitor & Hardware Control
- Touch Panel LRC Parser & Lyrics
- Module: base.py
- Module: main.py
- Module: main_legacy.py
- Module: cdpanel.cpp
- Module: CdPlayerApi.kt
- Module: hardware.rs
- Module: release.yml
- Module: main.py
- Module: main_legacy.py
- Module: cdpanel.cpp
- Module: CdPlayerMediaService.kt
- Module: cd_monitor.rs
- Module: lyrics.rs
- Module: main.rs
- Module: MainActivity.kt
- Module: main_legacy.py
- Module: main.py
- Module: lyrics.rs
- Module: ci.yml
- Module: ApiClient.kt
- Module: main.py
- Module: main_legacy.py
- Module: panel_server.py
- Module: base.py
- Module: main.py
- Module: main_legacy.py
- Module: lyrics.rs
- Module: cdpanel.cpp
- Module: cdpanel.cpp
- Module: start-kiosk.sh
- Module: cdpanel.cpp
- Module: cdpanel.cpp
- Module: pc_sender_windows.c
- Module: bt-bench-monitor.sh
- Module: lyrics.rs
- Module: lyrics.rs
- Module: cdpanel.cpp
- Module: main_legacy.py
- Module: main.py
- Module: bt-codec-switch.sh
- Module: cdpanel.cpp
- Module: cdpanel.cpp
- Module: build-rpi.sh
- Module: install.sh
- Module: deploy.sh
- Module: install_linux.sh
- Module: rpi-clang++.sh
- Module: rpi-clang.sh
- Module: sync-rpi-sysroot.sh
- Module: sw-visualizer.js
- Module: deploy.sh
- Module: setup-kiosk.sh
- Module: app.js
- Module: cdplayer.js
- Module: Cargo.toml

## God Nodes (most connected - your core abstractions)
1. `AppContext` - 59 edges
2. `LyricsManager` - 46 edges
3. `get_snapshot()` - 43 edges
4. `PlayerData` - 41 edges
5. `RipData` - 33 edges
6. `Act` - 33 edges
7. `run_rip_pipeline()` - 31 edges
8. `MainViewModel` - 29 edges
9. `main()` - 26 edges
10. `start_playback_locked()` - 25 edges

## Surprising Connections (you probably didn't know these)
- `udp_rx_thread_func()` --calls--> `pc_unpack_pcm24_to_s32()`  [INFERRED]
  pc_audio_engine.c → pc_send/pc_protocol.h
- `udp_rx_thread_func()` --calls--> `pc_decode_adpcm4_to_s32()`  [INFERRED]
  pc_audio_engine.c → pc_send/pc_protocol.h
- `udp_rx_thread_func()` --calls--> `pc_has_magic()`  [INFERRED]
  pc_audio_engine.c → pc_send/pc_protocol.h
- `udp_rx_thread_func()` --calls--> `pc_is_supported_rate()`  [INFERRED]
  pc_audio_engine.c → pc_send/pc_protocol.h
- `udp_rx_thread_func()` --calls--> `pc_rd_u16_le()`  [INFERRED]
  pc_audio_engine.c → pc_send/pc_protocol.h

## Import Cycles
- 1-file cycle: `src/hardware.rs -> src/hardware.rs`

## Communities (89 total, 37 thin omitted)

### Community 0 - "HTTP Server & Audio Routing"
Cohesion: 0.12
Nodes (66): cdda_set_track_title(), eject_cd_tray(), build_toc_param(), detect_local_editor_url(), AppContext, apply_rip_metadata_params(), create_router(), extract_multipart_part() (+58 more)

### Community 1 - "FLAC Ripper & NFS Pipeline"
Cohesion: 0.06
Nodes (55): api_base_url(), apply_rip_owner_and_mode(), BATCH_SECTORS, build_http_client(), build_rip_metadata_b64(), build_rip_metadata_b64_encodes_expected_json_contract(), CDDA_SECTOR_BYTES, check_api_health_rtt() (+47 more)

### Community 2 - "Bluetooth BlueZ & Playback Control"
Cohesion: 0.08
Nodes (27): AUDIO_SOURCE_UUID, auto_connect_and_apply(), BluetoothController, call_media_method(), dbus_call(), find_player_paths(), HFP_AG_UUID, is_audio_device_props() (+19 more)

### Community 3 - "Touch Panel Core & Threading"
Cohesion: 0.06
Nodes (34): ActionCmd, endpoint, payload, append_utf8_cp(), format_gb(), format_mb(), format_time(), http_get() (+26 more)

### Community 4 - "Native C CDDA Engine"
Cohesion: 0.08
Nodes (35): cdda_close(), cdda_get_status(), cdda_init(), cdda_play(), cdda_play_and_rip(), cdda_play_internal(), cdda_read_disc_info(), cdda_stop() (+27 more)

### Community 5 - "Web UI Controller (app.js)"
Cohesion: 0.05
Nodes (51): applyRelease(), btnApplyManual, btnBluetooth, btnEject, btnLoad, btnLookup, btnModalClose, btnNext (+43 more)

### Community 6 - "MusicBrainz & Cover Enrichment"
Cohesion: 0.10
Nodes (45): accept_album_candidate(), accept_track_candidate(), AlbumEnrichment, clean_cover_query(), clean_cover_query_strips_topic_and_noise_tags(), DeezerAlbum, DeezerAlbumDetail, DeezerAlbumSearchResp (+37 more)

### Community 7 - "Linux PC Audio Sender (Pulse/PipeWire)"
Cohesion: 0.08
Nodes (25): pc_frames_peak_f32(), cap_avail(), cap_read(), cap_skip_oldest(), cap_write(), configure_sudo_pulse_environment(), connect_best_pi(), ctx_state_cb() (+17 more)

### Community 8 - "Touch Panel Actions & Hit Targets"
Cohesion: 0.05
Nodes (38): Act, A_BACK, A_BT, A_EJECT, A_GO_DAC, A_GO_PLAYER, A_GO_RIP, A_GO_VOL (+30 more)

### Community 9 - "PC Audio TCP/UDP 4010 Control"
Cohesion: 0.10
Nodes (22): main(), busy_reason_blocks_pc_audio_when_bluetooth_active_even_disconnected(), busy_reason_blocks_pc_audio_when_rip_active_even_if_paused(), busy_reason_locked(), get_error_string(), pc_audio_close(), pc_audio_get_error(), pc_audio_init() (+14 more)

### Community 11 - "Touch Panel Contraportada Renderer"
Cohesion: 0.19
Nodes (33): button(), cell(), colors_equal_exact(), cover_panel(), create_loading_disc_tex(), draw_circle_filled(), draw_dac(), draw_icon_next() (+25 more)

### Community 12 - "Android Media Session Service"
Cohesion: 0.08
Nodes (3): CdPlayerMediaService, LocalBinder, Callback

### Community 13 - "Windows PC Audio Sender (WASAPI)"
Cohesion: 0.10
Nodes (18): any_active_audio_session(), connect_best_pi(), discover_udp_pi(), find_endpoint_by_substr(), get_device_name_utf8(), handle_startup_reg(), hermite4(), init_cache_path() (+10 more)

### Community 14 - "Native C PC Audio ALSA Engine"
Cohesion: 0.10
Nodes (17): alsa_tx_thread_func(), bind_udp_socket(), monotonic_us(), open_alsa_best(), pc_audio_close(), pc_audio_init(), pc_audio_start_session(), pc_audio_stop_session() (+9 more)

### Community 15 - "Better Lyrics & LLM Translation"
Cohesion: 0.07
Nodes (26): build_translation_batches(), build_translation_batches_preserves_order_and_neighbor_context(), DEFAULT_CDPLAYER_API_URL, DEFAULT_TR_OVERRIDES_PATH, KANGXI_TO_CJK, LYRICS_LRC_PATH, LYRICS_LRC_TMP_PATH, LyricsEditDraft (+18 more)

### Community 16 - "PlayerState & BT Clock"
Cohesion: 0.14
Nodes (14): cdda_rip_stop(), bt_clock_advances_monotonically_and_filters_invalid_positions(), bt_clock_filters_one_shot_backward_packet_and_snaps_large_seek(), bt_clock_ignores_duplicates_and_small_jitter(), bt_clock_pause_resume_holds_position(), bt_clock_rejects_stale_position_on_track_change(), BtPlaybackClock, PlayerState (+6 more)

### Community 17 - "Android Compose Main Screen"
Cohesion: 0.09
Nodes (8): CdPlayerControlsCard(), ConnectionCard(), formatDuration(), ModeSelectorCard(), StatusAndVuCard(), StreamingButton(), TrackItem(), TrackListCard()

### Community 18 - "Touch Panel PlayerData State"
Cohesion: 0.06
Nodes (31): can_open_rip(), can_start_rip(), PlayerData, album_artist, album_title, bit_perfect, bluetooth_active, bt_album (+23 more)

### Community 19 - "Touch Panel Modals & Previews"
Cohesion: 0.10
Nodes (28): clear_text_cache(), colors_close(), create_synthetic_light_cover(), create_synthetic_preview_cover(), draw_tr_modal(), extract_palette_from_surface(), lerp_color(), load_preview_romaji_lyrics() (+20 more)

### Community 20 - "Touch Panel Rip UI State"
Cohesion: 0.07
Nodes (30): RipData, accuraterip_checked, accuraterip_label, accuraterip_ok, active, album_genre, album_year, bitrate_mbps (+22 more)

### Community 21 - "PC Audio Protocol & ADPCM4 Codec"
Cohesion: 0.18
Nodes (26): udp_rx_thread_func(), pc_decode_adpcm4_to_s32(), pc_encode_adpcm4(), pc_has_magic(), pc_ima_dec_sample(), pc_ima_enc_sample(), pc_is_supported_rate(), pc_pack_pcm16_tpdf_le() (+18 more)

### Community 22 - "CDDA Rust FFI Bindings"
Cohesion: 0.16
Nodes (21): c_char_to_string(), c_char_to_string_stops_at_nul_and_trims(), cdda_get_channel_volume(), cdda_init(), cdda_pause(), cdda_play(), cdda_play_and_rip(), cdda_read_disc_info() (+13 more)

### Community 23 - "Optical Monitor & Hardware Control"
Cohesion: 0.24
Nodes (13): cdda_get_status(), kill_children_blocking(), LyricsManager, monitor_playback_fallback(), monitor_playback_native(), pause_playback(), resume_playback(), start_playback_inner() (+5 more)

### Community 24 - "Touch Panel LRC Parser & Lyrics"
Cohesion: 0.08
Nodes (23): LyricLine, end_t, full_text, romaji, segs, start_t, translation, LyricSeg (+15 more)

### Community 28 - "Module: cdpanel.cpp"
Cohesion: 0.10
Nodes (23): CachedTex, sz, tex, ensure_active_metrics(), ensure_wrapped(), FontPair, cjk, main (+15 more)

### Community 29 - "Module: CdPlayerApi.kt"
Cohesion: 0.24
Nodes (5): CdPlayerApi, PlayerStateResponse, PlayRequest, TrackInfo, TrackSelectRequest

### Community 30 - "Module: hardware.rs"
Cohesion: 0.12
Nodes (16): CDROM_DRIVE_STATUS, CDROM_LOCKDOOR, CDROM_SELECT_SPEED, CDROMEJECT, CDS_DISC_OK, CDS_DRIVE_NOT_READY, CDS_NO_DISC, CDS_TRAY_OPEN (+8 more)

### Community 31 - "Module: release.yml"
Cohesion: 0.08
Nodes (23): name, runs-on, steps, jobs, build-and-release, name, on, push (+15 more)

### Community 32 - "Module: main.py"
Cohesion: 0.14
Nodes (14): CDDiscInfoC, do_eject(), do_load(), do_refresh(), CDStatusC, check_cd_inserted(), get_cd_device(), get_track_list() (+6 more)

### Community 33 - "Module: main_legacy.py"
Cohesion: 0.14
Nodes (14): CDDiscInfoC, do_eject(), do_load(), do_refresh(), CDStatusC, check_cd_inserted(), get_cd_device(), get_track_list() (+6 more)

### Community 34 - "Module: cdpanel.cpp"
Cohesion: 0.09
Nodes (23): ActiveLineMetrics, font, line_h, line_idx, lines, spans, WrappedLine, byte_end (+15 more)

### Community 36 - "Module: cd_monitor.rs"
Cohesion: 0.17
Nodes (9): auto_enrich_musicbrainz(), enrich_cd_cover_only(), get_track_list(), spawn_cd_insertion_monitor(), cdda_close(), check_cd_inserted(), get_cd_device(), set_drive_speed() (+1 more)

### Community 37 - "Module: lyrics.rs"
Cohesion: 0.20
Nodes (15): apply_translation_map_inserts_tr_after_romaji_and_is_idempotent(), apply_translation_map_sanitizes_newlines(), apply_translation_map_to_lrc(), cdplayer_api_base_url(), detect_tr_editor_url(), extract_lrc_entries(), extract_lrc_timestamp(), LrcVerseEntry (+7 more)

### Community 42 - "Module: lyrics.rs"
Cohesion: 0.16
Nodes (17): decode_xml_entities(), format_timestamp(), format_word_tag(), lrclib_entry_to_fetched(), lrclib_japanese_yaml_no_spurious_spaces(), lrclib_lyricsfile_parses_real_yaml_words(), LrclibEntry, normalize_cjk_compat() (+9 more)

### Community 43 - "Module: ci.yml"
Cohesion: 0.12
Nodes (16): name, runs-on, steps, jobs, build, name, on, pull_request (+8 more)

### Community 45 - "Module: main.py"
Cohesion: 0.15
Nodes (5): auto_enrich_musicbrainz(), CDPlayerHTTPHandler, fetch_bg(), get_audio_interfaces(), musicbrainz_lookup()

### Community 46 - "Module: main_legacy.py"
Cohesion: 0.14
Nodes (6): detect_usb_dac(), get_audio_interfaces(), pc_audio_receiver_loop(), run_server(), stop_study_streams(), sync_external_volume()

### Community 49 - "Module: main.py"
Cohesion: 0.17
Nodes (5): detect_usb_dac(), pc_audio_receiver_loop(), run_server(), stop_study_streams(), sync_external_volume()

### Community 50 - "Module: main_legacy.py"
Cohesion: 0.18
Nodes (4): auto_enrich_musicbrainz(), CDPlayerHTTPHandler, fetch_bg(), musicbrainz_lookup()

### Community 51 - "Module: lyrics.rs"
Cohesion: 0.19
Nodes (9): CachedLyrics, clean_artist(), clean_title(), clean_title_strips_remaster_suffixes(), FetchedLyrics, format_lrc_file(), is_placeholder_title(), normalize_key() (+1 more)

### Community 52 - "Module: cdpanel.cpp"
Cohesion: 0.17
Nodes (12): detect_connected_dac(), RealDacInfo, active_source, alsa_device, card_desc, card_id, card_name, connected (+4 more)

### Community 53 - "Module: cdpanel.cpp"
Cohesion: 0.18
Nodes (11): PreviewKind, PREVIEW_CD_RIP, PREVIEW_LYRICS_ES, PREVIEW_LYRICS_LINE, PREVIEW_LYRICS_ROMAJI, PREVIEW_RIP, PREVIEW_RIP_DETAILS, PREVIEW_RIP_MODAL1 (+3 more)

### Community 54 - "Module: start-kiosk.sh"
Cohesion: 0.18
Nodes (10): COG_HIDE_CURSOR, GTK_CURSOR_THEME_NAME, GTK_CURSOR_THEME_SIZE, start-kiosk.sh script, WLR_NO_HARDWARE_CURSORS, WPE_HIDE_CURSOR, WPE_WL_NO_CURSOR, XCURSOR_SIZE (+2 more)

### Community 55 - "Module: cdpanel.cpp"
Cohesion: 0.25
Nodes (8): TrEditState, current_translation, editor_url, initial_translation, line_index, line_text, romaji, song_key

### Community 56 - "Module: cdpanel.cpp"
Cohesion: 0.25
Nodes (8): View, V_BT, V_BT_LYRICS, V_CD, V_CD_LYRICS, V_LOADING, V_NODISC, V_PC

### Community 58 - "Module: bt-bench-monitor.sh"
Cohesion: 0.52
Nodes (6): get_a2dp_pcm(), get_pcm_info(), get_proc_ticks(), parse_hci(), parse_ttyama(), bt-bench-monitor.sh script

### Community 59 - "Module: lyrics.rs"
Cohesion: 0.33
Nodes (6): apply_romaji_map_inserts_comment_after_japanese_and_enhanced_lrc_lines(), apply_romaji_map_to_lrc(), contains_japanese(), contains_japanese_detects_kana_kanji_and_ignores_latin(), extract_lrc_plain_text(), strip_word_tags()

### Community 60 - "Module: lyrics.rs"
Cohesion: 0.33
Nodes (3): load_tr_overrides(), LyricsSnapshot, tr_overrides_path()

### Community 61 - "Module: cdpanel.cpp"
Cohesion: 0.33
Nodes (6): SegSpan, e, line_no, s, x0, x1

### Community 64 - "Module: bt-codec-switch.sh"
Cohesion: 0.70
Nodes (4): bt-codec-switch.sh script, show_status(), usage(), write_override()

### Community 65 - "Module: cdpanel.cpp"
Cohesion: 0.40
Nodes (5): PanelScreen, SCREEN_DAC, SCREEN_PLAYER, SCREEN_RIP, SCREEN_VOLUME

### Community 66 - "Module: cdpanel.cpp"
Cohesion: 0.40
Nodes (5): RipModal, RIP_MODAL_ASK_COPY, RIP_MODAL_ASK_META, RIP_MODAL_NONE, RIP_MODAL_WEB_URL

## Knowledge Gaps
- **223 isolated node(s):** `cdplayer`, `bg_deep`, `bg_mid`, `accent`, `accent_soft` (+218 more)
  These have ≤1 connection - possible missing edges. (Counts symbols only; 616 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **37 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `PlayerStateResponse` connect `Module: CdPlayerApi.kt` to `Android RTP Audio Streamer`, `Android Media Session Service`, `Module: CdPlayerMediaService.kt`?**
  _High betweenness centrality (0.156) - this node is a cross-community bridge._
- **What connects `cdplayer`, `bg_deep`, `bg_mid` to the rest of the system?**
  _223 weakly-connected nodes found - possible missing edges._
- **Should `HTTP Server & Audio Routing` be split into smaller, more focused modules?**
  _Cohesion score 0.11522233041220382 - nodes in this community are weakly interconnected._
- **Why does `MainViewModel` connect `Module: CdPlayerMediaService.kt` to `Android RTP Audio Streamer`, `Android Media Session Service`, `Android Compose Main Screen`, `Module: CdPlayerApi.kt`, `Module: MainActivity.kt`?**
  _High betweenness centrality (0.065) - this node is a cross-community bridge._
- **Should `FLAC Ripper & NFS Pipeline` be split into smaller, more focused modules?**
  _Cohesion score 0.056576576576576575 - nodes in this community are weakly interconnected._
- **Why does `LyricsManager` connect `Optical Monitor & Hardware Control` to `HTTP Server & Audio Routing`, `FLAC Ripper & NFS Pipeline`, `Bluetooth BlueZ & Playback Control`, `PC Audio TCP/UDP 4010 Control`, `Better Lyrics & LLM Translation`, `Module: cd_monitor.rs`, `Module: lyrics.rs`, `Module: main.rs`, `Module: lyrics.rs`, `Module: lyrics.rs`, `Module: lyrics.rs`, `Module: lyrics.rs`?**
  _High betweenness centrality (0.062) - this node is a cross-community bridge._
- **Should `Bluetooth BlueZ & Playback Control` be split into smaller, more focused modules?**
  _Cohesion score 0.07853107344632769 - nodes in this community are weakly interconnected._