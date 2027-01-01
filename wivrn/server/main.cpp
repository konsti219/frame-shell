/*
 * WiVRn VR streaming
 * Copyright (C) 2022-2026 Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022-2026  Patrick Nicolas <patricknicolas@laposte.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

// Original copyright, from very old copy-pasted parts
// Copyright 2022, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Main file for WiVRn Monado service.
 */

#include "application.h"
#include "sleep_inhibitor.h"
#include "target_ipc_defaults.h"
#include "util/u_trace_marker.h"

#include "active_runtime.h"
#include "avahi_publisher.h"
#include "driver/configuration.h"
#include "driver/wivrn_connection.h"
#include "exit_codes.h"
#include "frame_abi.h"
#include "hostname.h"
#include "ipc_server_cb.h"
#include "link_probe.h"
#include "protocol_version.h"
#include "start_application.h"
#include "start_systemd_unit.h"
#include "utils/flatpak.h"
#include "utils/overloaded.h"
#include "version.h"
#include "wivrn_config.h"
#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "wivrn_sockets.h"

#include "wivrn_server_dbus.h"

#include <CLI/CLI.hpp>
#include <avahi-glib/glib-watch.h>
#include <chrono> // IWYU pragma: keep
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <libnotify/notification.h>
#include <magic_enum.hpp>
#include <memory>
#include <poll.h>
#include <random>
#include <spawn.h>
#include <sys/signalfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include <gio/gio.h>
#include <glib-unix.h>
#include <glib.h>
#include <libnotify/notify.h>

#include <shared/ipc_protocol.h>
#include <util/u_file.h>

extern "C"
{
#include <util/u_metrics.h>
}

// Insert the on load constructor to init trace marker.
U_TRACE_TARGET_SETUP(U_TRACE_WHICH_SERVICE)

extern "C"
{
	int listen_socket = -1;
}

using namespace wivrn;
using namespace std::chrono_literals;

static std::unique_ptr<TCPListener> listener;
std::optional<wivrn::typed_socket<wivrn::UnixDatagram, from_monado::packets, to_monado::packets>> wivrn_ipc_socket_main_loop;
std::optional<wivrn::typed_socket<wivrn::UnixDatagram, to_monado::packets, from_monado::packets>> wivrn_ipc_socket_monado;

std::filesystem::path socket_path()
{
	char sock_file[PATH_MAX];
	size_t size = u_file_get_path_in_runtime_dir(XRT_IPC_MSG_SOCK_FILENAME, sock_file, PATH_MAX);

	return {sock_file, sock_file + size};
}

int create_listen_socket()
{
	sockaddr_un addr{};

	auto sock_file = socket_path();
	if (sock_file.native().size() >= std::size(addr.sun_path))
		throw std::runtime_error("Socket file name too long");

	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, sock_file.c_str());

	int fd = socket(PF_UNIX, SOCK_STREAM, 0);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	int ret = bind(fd, (struct sockaddr *)&addr, sizeof(addr));

	// no other instance is running, or we would have never arrived here
	if (ret < 0 && errno == EADDRINUSE)
	{
		std::cerr << "Removing stale socket file " << sock_file << std::endl;

		ret = unlink(sock_file.c_str());
		if (ret < 0)
		{
			std::cerr << "Failed to remove stale socket file " << sock_file << ": " << strerror(errno) << std::endl;
			throw std::system_error(errno, std::system_category());
		}
		ret = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
	}

	if (ret < 0)
	{
		std::cerr << "Could not bind socket to path " << sock_file << ": " << strerror(errno) << ". Is the service running already?" << std::endl;
		if (errno == EADDRINUSE)
		{
			std::cerr << "If WiVRn is not running, delete " << sock_file << " before starting a new instance" << std::endl;
		}
		close(fd);
		throw std::system_error(errno, std::system_category());
	}

	ret = listen(fd, IPC_MAX_CLIENTS);
	if (ret < 0)
	{
		close(fd);
		throw std::system_error(errno, std::system_category());
	}

	return fd;
}

static bool pressure_vessel_openxr_support()
{
	auto pv_var = std::getenv("PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES");
	return pv_var and pv_var == std::string_view("1");
}

// search for the directory in path named needle
// with d = /a/b/c/d/e and needle = c
// return /a/b/c
// if it can't be found, return the full path
static std::filesystem::path find_dir(const std::filesystem::path & d, const std::filesystem::path & needle)
{
	for (auto copy = d; copy != copy.parent_path(); copy = copy.parent_path())
	{
		if (copy.filename() == needle)
			return copy;
	}
	return d;
}

static std::string steam_command()
{
	std::string command;

	if (not pressure_vessel_openxr_support())
		command = "PRESSURE_VESSEL_IMPORT_OPENXR_1_RUNTIMES=1 ";

	std::string_view home{"\0", 1};
	if (auto h = std::getenv("HOME"))
		home = h;

	if (auto p = active_runtime::openvr_compat_path().string(); not p.empty())
	{
		// /usr cannot be shared in pressure vessel container
		if (p.starts_with("/usr"))
			command += "VR_OVERRIDE=/run/host" + p + ' ';
		else if (p.starts_with("/var") and not p.starts_with(home))
			command += "PRESSURE_VESSEL_FILESYSTEMS_RW=" + find_dir(p, flatpak_key(flatpak::section::application, "name").value_or("")).string() + ' ';
	}

	if (not command.empty())
		command += "%command%";

	return command;
}

namespace
{
int control_pipe_fds[2];

GMainLoop * main_loop;
const AvahiPoll * poll_api;

guint server_watch;
guint server_kill_watch;
pid_t server_pid;
std::optional<std::jthread> connection_thread;

std::unique_ptr<children_manager> children;

bool quitting_main_loop;
bool session_initialized;
bool do_fork;
bool do_active_runtime;
#if WIVRN_FEATURE_DEBUG_GUI
bool show_debug_gui;
#endif
wivrn::service_publication publication;

guint listener_watch;
std::unique_ptr<wivrn::link_probe_responder> probe_responder;

wivrn_connection::encryption_state enc_state = wivrn_connection::encryption_state::enabled;
guint pairing_timeout;
std::string pin;
NotifyNotification * pin_notification;

// Delay until the next connection is allowed, increased after each incorrect attempt
const std::chrono::milliseconds default_delay_next_try = 10ms;
std::chrono::milliseconds delay_next_try = default_delay_next_try;

WivrnServer * dbus_server;

/* TODO: Document FSM
 */
std::optional<active_runtime> runtime_setter;
std::optional<avahi_publisher> publisher;
std::optional<sleep_inhibitor> inhibitor;

gboolean headset_connected(gint fd, GIOCondition condition, gpointer user_data);
void stop_listening();
void on_headset_info_packet(const wivrn::from_headset::headset_info_packet & info);
void expose_known_keys_on_dbus();
void set_encryption_state(wivrn_connection::encryption_state new_enc_state);

void start_publishing();
void stop_publishing();

void update_fsm();

void run_server(configuration config)
{
	setenv("AMD_DEBUG", "lowlatencyenc", false);
	setenv("INTEL_DEBUG", "noccs", false);
	setenv("XRT_LOG", "info", false);
	wivrn::ipc_server_cb server_cb;
	ipc_server_main_info server_info{
	        .udgci = {
	                .window_title = "WiVRn",
#if WIVRN_FEATURE_DEBUG_GUI
	                .open = (config.debug_gui or show_debug_gui) ? U_DEBUG_GUI_OPEN_ALWAYS : U_DEBUG_GUI_OPEN_AUTO,
#else
	                .open = U_DEBUG_GUI_OPEN_NEVER,
#endif
	        },
	        .no_stdin = true,
	        .socket_filename = XRT_IPC_MSG_SOCK_FILENAME,
	        .pid_filename = XRT_IPC_SERVICE_PID_FILENAME,
	};
	u_metrics_init();
	int ret = ipc_server_main_common(&server_info, &server_cb, nullptr);
	u_metrics_close();
	exit(ret);
}

void spawn_server(TCP tcp)
{
	int bootstrap[2];
	if (pipe2(bootstrap, O_CLOEXEC) < 0)
		throw std::system_error(errno, std::generic_category());
	fd_base bootstrap_read{bootstrap[0]}, bootstrap_write{bootstrap[1]};
	auto settings = nlohmann::json{{"state", int(enc_state)}, {"pin", pin}}.dump();
	if (write(bootstrap_write, settings.data(), settings.size()) != ssize_t(settings.size()))
		throw std::system_error(errno, std::generic_category());
	bootstrap_write = fd_base{};

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	const int descriptors[] = {tcp.get_fd(), control_pipe_fds[1], listen_socket, bootstrap_read.get_fd()};
	for (size_t i = 0; i < std::size(descriptors); ++i)
		posix_spawn_file_actions_adddup2(&actions, descriptors[i], 100 + i);
	posix_spawnattr_t attributes;
	posix_spawnattr_init(&attributes);
	posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
	std::vector<std::string> args{"wivrn-server", "--session", "100", "101", "102", "103"};
	auto config = configuration::get_config_file();
	if (std::filesystem::exists(config))
	{
		args.emplace_back("-f");
		args.push_back(config.string());
	}
	std::vector<char *> argv;
	for (auto & arg: args)
		argv.push_back(arg.data());
	argv.push_back(nullptr);
	int error = posix_spawn(&server_pid, "/proc/self/exe", &actions, &attributes, argv.data(), environ);
	posix_spawnattr_destroy(&attributes);
	posix_spawn_file_actions_destroy(&actions);
	if (error)
		throw std::system_error(error, std::generic_category());

	session_initialized = false;
	std::cerr << "Server started, PID " << server_pid << std::endl;
	assert(server_watch == 0);
	assert(server_kill_watch == 0);
	wivrn_server_set_session_running(dbus_server, true);
	server_watch = g_child_watch_add(server_pid, [](pid_t, int status, void *) {
        wivrn_server_set_session_running(dbus_server, false);
        display_child_status(status, "Server");
        g_source_remove(server_watch);
        if (server_kill_watch) g_source_remove(server_kill_watch);
        server_watch = 0;
        server_kill_watch = 0;
        if (WIFEXITED(status) && WEXITSTATUS(status) == 73)
            delay_next_try *= 2;
        // Monado unlinks its socket on exit, so the next session needs a newly bound listener.
        close(listen_socket);
        listen_socket = create_listen_socket();
        update_fsm(); }, nullptr);
	if (do_active_runtime)
		runtime_setter.emplace();
}

void kill_server()
{
	wivrn_ipc_socket_main_loop->send(to_monado::stop{});

	// Send SIGTERM after 1s if it is still running
	server_kill_watch = g_timeout_add(3500, [](void *) {
        server_kill_watch = 0;
		assert(server_pid > 0);
		kill(-server_pid, SIGTERM);
		return G_SOURCE_REMOVE; }, 0);
}

void start_listening()
{
	if (listener)
		return;

	assert(listener_watch == 0);

	listener = std::make_unique<TCPListener>(configuration().port);
	probe_responder = std::make_unique<wivrn::link_probe_responder>(configuration().port);
	auto source_listener = g_unix_fd_source_new(listener->get_fd(), GIOCondition::G_IO_IN);
	g_source_set_callback(source_listener, G_SOURCE_FUNC(&headset_connected), nullptr, nullptr);
	listener_watch = g_source_attach(source_listener, nullptr);
	g_source_unref(source_listener);
}

void stop_listening()
{
	probe_responder.reset();
	if (!listener)
		return;

	assert(listener_watch != 0);

	g_source_remove(listener_watch);
	listener_watch = 0;
	listener.reset();
}

void start_publishing()
{
	switch (publication)
	{
		case wivrn::service_publication::none:
			return;

		case wivrn::service_publication::avahi: {
			if (publisher)
				return;

			char protocol_string[17];
			sprintf(protocol_string, "%016" PRIx64, wivrn::protocol_version);
			std::map<std::string, std::string> TXT = {
			        {"protocol", protocol_string},
			        {"version", wivrn::display_version()},
			        {"cookie", server_cookie()},
			        {"pc_name", wivrn::hostname()},
			};
			auto configuration = wivrn::configuration();
			publisher.emplace(poll_api, configuration.hostname, "_wivrn._tcp", configuration.port, TXT);
		}
	}
}

void stop_publishing()
{
	publisher.reset();
}

void update_fsm()
{
	bool server_running = server_watch != 0 or connection_thread;
	bool app_running = children->running();

	if (quitting_main_loop)
	{
		connection_thread.reset();

		if (server_running)
			kill_server();

		if (app_running)
			children->stop();

		if (not server_running and not app_running)
		{
			children.reset(nullptr);
			g_main_loop_quit(main_loop);
		}
	}
	else
	{
		if (not server_running and app_running)
			children->stop();

		if (not server_running)
		{
			runtime_setter.reset();

			g_timeout_add(delay_next_try.count(), [](void *) {
				start_listening();
				start_publishing();
				wivrn_server_set_headset_connected(dbus_server, false);
				return G_SOURCE_REMOVE; }, 0);
		}
	}
}

int sigint(void * sig_nr)
{
	std::cerr << strsignal((uintptr_t)sig_nr) << std::endl;

	quitting_main_loop = true;

	update_fsm();

	return G_SOURCE_CONTINUE;
}

gboolean headset_connected_success(void *)
{
	assert(connection_thread);
	connection_thread.reset();

	if (enc_state == wivrn_connection::encryption_state::pairing)
		set_encryption_state(wivrn_connection::encryption_state::enabled);

	std::cerr << "Client connected" << std::endl;

	expose_known_keys_on_dbus();

	configuration c;
	run_server(c);
	try
	{
		children->start_application(c.application);
	}
	catch (std::exception & e)
	{
		std::cerr << "Failed to start application: " << e.what() << std::endl;
	}

	delay_next_try = default_delay_next_try;

	connection.reset();
	return G_SOURCE_REMOVE;
}

gboolean headset_connected_failed(void *)
{
	assert(connection_thread);
	connection_thread.reset();

	update_fsm();
	return G_SOURCE_REMOVE;
}

gboolean headset_connected_incorrect_pin(void *)
{
	assert(connection_thread);
	connection_thread.reset();

	delay_next_try = 2 * delay_next_try;
	std::cerr << "Waiting " << delay_next_try << " until the next attempt is allowed" << std::endl;

	update_fsm();
	return G_SOURCE_REMOVE;
}

gboolean headset_connected(gint fd, GIOCondition condition, gpointer user_data)
{
	assert(server_watch == 0);
	assert(not children->running());
	assert(not connection_thread);
	assert(listener);

	TCP tcp = listener->accept().first;
	stop_listening();
	stop_publishing();

	if (do_fork)
	{
		try
		{
			spawn_server(std::move(tcp));
		}
		catch (const std::exception & e)
		{
			std::cerr << "Starting session failed: " << e.what() << std::endl;
			update_fsm();
		}
		return G_SOURCE_CONTINUE;
	}

	connection_thread.emplace([](std::stop_token stop_token, TCP && tcp, std::string pin, wivrn_connection::encryption_state enc_state) {
		try
		{
			connection = std::make_unique<wivrn_connection>(stop_token, enc_state, pin, std::move(tcp));
			g_main_context_invoke(nullptr, &headset_connected_success, nullptr);
		}
		catch (wivrn::incorrect_pin &)
		{
			std::cerr << "Incorrect PIN" << std::endl;
			g_main_context_invoke(nullptr, &headset_connected_incorrect_pin, nullptr);
		}
		catch (std::exception & e)
		{
			std::cerr << "Client connection failed: " << e.what() << std::endl;
			g_main_context_invoke(nullptr, &headset_connected_failed, nullptr);
		}
	},
	                          std::move(tcp),
	                          pin,
	                          enc_state);

	return G_SOURCE_CONTINUE;
}

gboolean control_received(gint fd, GIOCondition condition, gpointer user_data)
{
	auto packet = wivrn_ipc_socket_main_loop->receive();
	if (packet)
	{
		std::visit(utils::overloaded{
		                   [&](const wivrn::from_headset::headset_info_packet & info) {
			                   if (!session_initialized)
			                   {
				                   session_initialized = true;
				                   delay_next_try = default_delay_next_try;
				                   expose_known_keys_on_dbus();
				                   if (enc_state == wivrn_connection::encryption_state::pairing)
					                   set_encryption_state(wivrn_connection::encryption_state::enabled);
				                   try
				                   {
					                   children->start_application(configuration().application);
				                   }
				                   catch (const std::exception & e)
				                   {
					                   std::cerr << "Failed to start application: " << e.what() << std::endl;
				                   }
			                   }
			                   on_headset_info_packet(info);
			                   inhibitor.emplace();
			                   wivrn_server_set_headset_connected(dbus_server, true);
		                   },
		                   [&](const wivrn::from_headset::settings_changed & settings) {
			                   wivrn_server_set_preferred_refresh_rate(dbus_server, settings.preferred_refresh_rate);
			                   wivrn_server_set_bitrate(dbus_server, settings.bitrate_bps);
		                   },
		                   [&](const wivrn::from_headset::start_app & request) {
			                   const auto & apps = list_applications();
			                   if (auto it = apps.find(request.app_id); it != apps.end())
			                   {
				                   try
				                   {
					                   // A Flatpak opens Steam's URLs through the OpenURI portal, with the host's handler
					                   if (it->second.url and wivrn::is_flatpak())
					                   {
						                   std::cerr << "Opening " << *it->second.url << std::endl;
						                   GError * error = nullptr;
						                   if (not g_app_info_launch_default_for_uri(it->second.url->c_str(), nullptr, &error))
						                   {
							                   std::runtime_error e(error->message);
							                   g_error_free(error);
							                   throw e;
						                   }
					                   }
					                   else
						                   children->start_application(it->second.exec, it->second.path);
				                   }
				                   catch (std::exception & e)
				                   {
					                   std::cerr << "Failed to launch application " << it->second.name.at("") << ": " << e.what() << std::endl;
				                   }
			                   }
		                   },
		                   [&](const from_monado::headset_connected &) {
			                   stop_publishing();
			                   inhibitor.emplace();
			                   wivrn_server_set_headset_connected(dbus_server, true);
		                   },
		                   [&](const from_monado::headset_disconnected &) {
			                   start_publishing();
			                   inhibitor.reset();
			                   wivrn_server_set_headset_connected(dbus_server, false);
			                   wivrn_server_set_client_tab(dbus_server, "");
		                   },
		                   [&](const wivrn::from_headset::stream_tab_changed & event) {
			                   wivrn_server_set_client_tab(dbus_server, magic_enum::enum_name(event.tab).data());
		                   },
		                   [&](const from_monado::server_error & e) {
			                   wivrn_server_emit_server_error(dbus_server, e.where.c_str(), e.message.c_str());
		                   },
		           },
		           *packet);
	}

	return G_SOURCE_CONTINUE;
}

void set_encryption_state(wivrn_connection::encryption_state new_enc_state)
{
	// TODO translate the notifications
	if (pin_notification)
	{
		notify_notification_close(pin_notification, nullptr);
		g_object_unref(G_OBJECT(pin_notification));
		pin_notification = nullptr;
	}

	switch (new_enc_state)
	{
		case wivrn_connection::encryption_state::disabled:
			pin = "";
			std::cerr << "Encryption is disabled" << std::endl;
			wivrn_server_set_pairing_enabled(dbus_server, false);
			wivrn_server_set_encryption_enabled(dbus_server, false);
			break;

		case wivrn_connection::encryption_state::enabled:
			pin = "";
			if (enc_state != wivrn_connection::encryption_state::enabled)
				std::cerr << "Headset pairing is disabled" << std::endl;

			wivrn_server_set_pairing_enabled(dbus_server, false);
			wivrn_server_set_encryption_enabled(dbus_server, true);
			break;

		case wivrn_connection::encryption_state::pairing:
			std::random_device rd;
			std::mt19937 gen(rd());
			std::uniform_int_distribution<> distrib(0, 999999);

			char buffer[7];
			snprintf(buffer, 7, "%06d", distrib(gen));
			pin = buffer;
			std::cerr << "To pair a new headset use PIN code: " << pin << std::endl;
			wivrn_server_set_pairing_enabled(dbus_server, true);
			wivrn_server_set_encryption_enabled(dbus_server, true);

			// Desktop notification
			pin_notification = notify_notification_new("PIN", pin.c_str(), "dialog-password");
			notify_notification_set_timeout(pin_notification, NOTIFY_EXPIRES_NEVER);
			// TODO: notify_notification_set_image_from_pixbuf
			notify_notification_show(pin_notification, nullptr);

			break;
	}

	enc_state = new_enc_state;
	wivrn_server_set_pin(dbus_server, pin.c_str());
}

gboolean on_handle_disconnect(WivrnServer * skeleton,
                              GDBusMethodInvocation * invocation,
                              gpointer user_data)
{
	wivrn_ipc_socket_main_loop->send(to_monado::disconnect{});

	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_quit(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	quitting_main_loop = true;
	update_fsm();

	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_revoke_key(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);

	char * publickey;
	g_variant_get_child(args, 0, "s", &publickey);

	wivrn::remove_known_key(publickey);

	g_free(publickey);

	expose_known_keys_on_dbus();
	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_rename_key(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);

	char * publickey;
	char * name;
	g_variant_get_child(args, 0, "s", &publickey);
	g_variant_get_child(args, 1, "s", &name);

	wivrn::rename_known_key({.public_key = publickey, .name = name});

	g_free(publickey);
	g_free(name);

	expose_known_keys_on_dbus();
	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_enable_pairing(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	bool server_running = server_watch != 0 or connection_thread;
	if (server_running)
	{
		std::cerr << "Cannot enable pairing while session is active." << pin << std::endl;
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", ""));

		return G_SOURCE_CONTINUE;
	}

	set_encryption_state(wivrn_connection::encryption_state::pairing);

	if (pairing_timeout)
		g_source_remove(pairing_timeout);

	int timeout_secs;
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);
	g_variant_get_child(args, 0, "i", &timeout_secs);

	if (timeout_secs > 0)
	{
		pairing_timeout = g_timeout_add(timeout_secs * 1000, [](void *) {
			pairing_timeout = 0;
			set_encryption_state(wivrn_connection::encryption_state::enabled);
			return G_SOURCE_REMOVE; }, nullptr);
	}

	g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", pin.c_str()));
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_disable_pairing(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	set_encryption_state(wivrn_connection::encryption_state::enabled);
	g_dbus_method_invocation_return_value(invocation, nullptr);
	return G_SOURCE_CONTINUE;
}

gboolean on_handle_set_client_tab(WivrnServer * skeleton, GDBusMethodInvocation * invocation, gpointer user_data)
{
	GVariant * args = g_dbus_method_invocation_get_parameters(invocation);
	char * c_tab;
	g_variant_get_child(args, 0, "s", &c_tab);
	std::string tab(c_tab);
	g_free(c_tab);

	for (auto [val, name]: magic_enum::enum_entries<stream_tab>())
	{
		if (tab == name)
		{
			wivrn_ipc_socket_main_loop->send(to_headset::stream_tab_change{.tab = val});
			g_dbus_method_invocation_return_value(invocation, nullptr);
			return G_SOURCE_CONTINUE;
		}
	}

	std::cerr << "Invalid tab name " << tab << std::endl;
	g_dbus_method_invocation_return_dbus_error(invocation, "io.github.wivrn.Server.InvalidTab", "invalid tab");
	return G_SOURCE_CONTINUE;
}

void on_bitrate(WivrnServer * server, const GParamSpec * pspec, gpointer data)
{
	auto bitrate = wivrn_server_get_bitrate(server);
	if (bitrate > 0)
		wivrn_ipc_socket_main_loop->send(to_monado::set_bitrate{bitrate});
}

void on_json_configuration(WivrnServer * server, const GParamSpec * pspec, gpointer data)
{
	const char * json = wivrn_server_get_json_configuration(server);

	std::filesystem::path config = configuration::get_config_file();
	std::filesystem::path config_new = config;
	config_new += ".new";

	{
		std::ofstream file(config_new);
		file.write(json, strlen(json));
	}

	std::error_code ec;
	std::filesystem::rename(config_new, config, ec);

	if (ec)
		std::cerr << "Failed to save configuration: " << ec.message() << std::endl;

	wivrn_server_set_steam_command(dbus_server, steam_command().c_str());
}

void expose_known_keys_on_dbus()
{
	GVariantBuilder * builder = g_variant_builder_new(G_VARIANT_TYPE("a(ssx)"));
	for (const auto & i: known_keys())
	{
		g_variant_builder_add(builder,
		                      "(ssx)",
		                      i.name.c_str(),
		                      i.public_key.c_str(),
		                      i.last_connection ? std::chrono::duration_cast<std::chrono::seconds>((*i.last_connection).time_since_epoch()).count() : 0);
	}
	GVariant * value = g_variant_new("a(ssx)", builder);
	g_variant_builder_unref(builder);
	wivrn_server_set_known_keys(dbus_server, value);
}

void on_headset_info_packet(const wivrn::from_headset::headset_info_packet & info)
{
	GVariantBuilder * builder;

	builder = g_variant_builder_new(G_VARIANT_TYPE("ad"));
	for (double rate: info.available_refresh_rates)
	{
		g_variant_builder_add(builder, "d", rate);
	}
	GVariant * value_refresh_rates = g_variant_new("ad", builder);
	g_variant_builder_unref(builder);
	wivrn_server_set_available_refresh_rates(dbus_server, value_refresh_rates);

	wivrn_server_set_preferred_refresh_rate(dbus_server, info.settings.preferred_refresh_rate);

	wivrn_server_set_bitrate(dbus_server, info.settings.bitrate_bps);

	auto speaker = info.speaker.value_or(wivrn::from_headset::headset_info_packet::audio_description{});
	wivrn_server_set_speaker_channels(dbus_server, speaker.num_channels);
	wivrn_server_set_speaker_sample_rate(dbus_server, speaker.sample_rate);

	auto mic = info.microphone.value_or(wivrn::from_headset::headset_info_packet::audio_description{});
	wivrn_server_set_mic_channels(dbus_server, mic.num_channels);
	wivrn_server_set_mic_sample_rate(dbus_server, mic.sample_rate);

	wivrn_server_set_hand_tracking(dbus_server, info.hand_tracking);
	wivrn_server_set_eye_gaze(dbus_server, info.eye_gaze);
	wivrn_server_set_face_tracking(dbus_server, info.face_tracking != wivrn::from_headset::face_type::none);

	std::vector<const char *> codecs;
	static const std::map<video_codec, const char *> codec_names = {
	        {h264, "h264"},
	        {h265, "h265"},
	        {av1, "av1"}};
	for (const auto & capability: info.supported_codecs)
	{
		auto it = codec_names.find(capability.codec);
		if (it != codec_names.end())
			codecs.push_back(it->second);
	}
	codecs.push_back(nullptr);
	wivrn_server_set_supported_codecs(dbus_server, codecs.data());
	wivrn_server_set_system_name(dbus_server, info.system_name.c_str());
}

void on_name_acquired(GDBusConnection * connection, const gchar * name, gpointer user_data)
{
	// Transient units would run on the host with the sandbox's environment: a Flatpak forks through flatpak-spawn
	try
	{
		if (wivrn::is_flatpak())
			throw std::runtime_error("Flatpak");
		children = std::make_unique<systemd_units_manager>(connection, update_fsm);
	}
	catch (...)
	{
		children = std::make_unique<forked_children>(update_fsm);
	}

	dbus_server = wivrn_server_skeleton_new();

	g_signal_connect(dbus_server,
	                 "handle-disconnect",
	                 G_CALLBACK(on_handle_disconnect),
	                 NULL);

	g_signal_connect(dbus_server,
	                 "handle-quit",
	                 G_CALLBACK(on_handle_quit),
	                 NULL);

	g_signal_connect(dbus_server,
	                 "handle-revoke-key",
	                 G_CALLBACK(on_handle_revoke_key),
	                 NULL);

	g_signal_connect(dbus_server,
	                 "handle-rename-key",
	                 G_CALLBACK(on_handle_rename_key),
	                 NULL);

	if (enc_state != wivrn_connection::encryption_state::disabled)
	{
		g_signal_connect(dbus_server,
		                 "handle-enable-pairing",
		                 G_CALLBACK(on_handle_enable_pairing),
		                 NULL);

		g_signal_connect(dbus_server,
		                 "handle-disable-pairing",
		                 G_CALLBACK(on_handle_disable_pairing),
		                 NULL);
	}

	g_signal_connect(dbus_server, "handle-set-client-tab", G_CALLBACK(on_handle_set_client_tab), NULL);

	wivrn_server_set_steam_command(dbus_server, steam_command().c_str());

	on_headset_info_packet({});

	std::string config;
	try
	{
		config = configuration::read_configuration().dump();
	}
	catch (std::exception & e)
	{
		std::cerr << "Invalid configuration: " << e.what() << std::endl;
	}
	wivrn_server_set_json_configuration(dbus_server, config.c_str());

	expose_known_keys_on_dbus();

	g_signal_connect(dbus_server, "notify::json-configuration", G_CALLBACK(on_json_configuration), NULL);
	g_signal_connect(dbus_server, "notify::bitrate", G_CALLBACK(on_bitrate), NULL);

	g_dbus_interface_skeleton_export(G_DBUS_INTERFACE_SKELETON(dbus_server),
	                                 connection,
	                                 "/io/github/wivrn/Server",
	                                 NULL);

	if (enc_state != wivrn_connection::encryption_state::disabled and known_keys().empty())
		set_encryption_state(wivrn_connection::encryption_state::pairing);
	else
		set_encryption_state(enc_state);

	wivrn_server_set_client_tab(dbus_server, "");
}

auto create_dbus_connection()
{
	// When process has cap_sys_nice, DBUS_SESSION_BUS_ADDRESS is ignored by gdbus
	GError * error = nullptr;
	if (const char * bus_address = getenv("DBUS_SESSION_BUS_ADDRESS"))
	{
		auto connection = g_dbus_connection_new_for_address_sync(
		        bus_address,
		        GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION | G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT),
		        nullptr,
		        nullptr,
		        &error);
		if (error)
		{
			auto msg = std::string("Failed to connect to dbus at ") + bus_address + ": " + error->message;
			g_error_free(error);
			throw std::runtime_error(msg);
		}
		return connection;
	}
	auto connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
	if (error)
	{
		auto msg = std::string("Failed to connect to session bus: ") + error->message;
		g_error_free(error);
		throw std::runtime_error(msg);
	}
	return connection;
}

} // namespace

int inner_main(int argc, char * argv[], bool show_instructions)
{
	std::cerr << "WiVRn " << wivrn::display_version() << " starting" << std::endl;
	if (show_instructions)
	{
		if (auto command = steam_command(); not command.empty())
			std::cerr << "For Steam games, set command to " << command << std::endl;
	}

	std::filesystem::create_directories(socket_path().parent_path());

	if (do_active_runtime)
		active_runtime::cleanup_openxr();
	listen_socket = create_listen_socket();

	// Initialize main loop
	main_loop = g_main_loop_new(nullptr, false);
	auto main_context = g_main_loop_get_context(main_loop);

	// avahi glib integration
	AvahiGLibPoll * glib_poll = avahi_glib_poll_new(main_context, G_PRIORITY_DEFAULT);
	poll_api = avahi_glib_poll_get(glib_poll);

	// Create a socket to report monado status to the main loop
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, control_pipe_fds) < 0)
	{
		perror("socketpair");
		return wivrn_exit_code::cannot_create_socketpair;
	}
	fcntl(control_pipe_fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(control_pipe_fds[1], F_SETFD, FD_CLOEXEC);
	wivrn_ipc_socket_main_loop.emplace(control_pipe_fds[0]);
	wivrn_ipc_socket_monado.emplace(control_pipe_fds[1]);

	auto control_listener = g_unix_fd_source_new(control_pipe_fds[0], GIOCondition::G_IO_IN);
	g_source_set_callback(control_listener, G_SOURCE_FUNC(&control_received), nullptr, nullptr);
	g_source_attach(control_listener, nullptr);
	g_source_unref(control_listener);

	// Initialize avahi publisher
	start_publishing();

	// Initialize listener
	start_listening();

	// Catch SIGINT & SIGTERM
	g_unix_signal_add(SIGINT, &sigint, (void *)SIGINT);
	g_unix_signal_add(SIGTERM, &sigint, (void *)SIGTERM);

	// Add dbus server
	auto connection = create_dbus_connection();
	g_bus_own_name_on_connection(connection,
	                             "io.github.wivrn.Server",
	                             G_BUS_NAME_OWNER_FLAGS_NONE,
	                             on_name_acquired,
	                             nullptr,
	                             nullptr,
	                             nullptr);

	// Initialize libnotify
	notify_init("Frame Shell");

	// Main loop
	g_main_loop_run(main_loop);

	// Cleanup
	notify_uninit();
	runtime_setter.reset();
	stop_publishing();
	stop_listening();
	avahi_glib_poll_free(glib_poll);
	g_main_loop_unref(main_loop);

	std::error_code ec;
	std::filesystem::remove(socket_path(), ec);

	return wivrn_exit_code::success;
}

int main(int argc, char * argv[])
{
	CLI::App app;

	std::string config_file;
	std::vector<int> session_fds;
	app.add_option("--session", session_fds)->expected(4)->group("");
	app.add_option("-f", config_file, "configuration file")->option_text("FILE")->check(CLI::ExistingFile);
	auto version_flag = app.add_flag("--version")->description("print version and exit");
	auto no_active_runtime = app.add_flag("--no-manage-active-runtime")->description("don't set the active runtime on connection");
	auto early_active_runtime = app.add_flag("--early-active-runtime")->description("forcibly manages the active runtime even if no headset present");
	auto no_instructions = app.add_flag("--no-instructions")->group("");
	auto no_fork = app.add_flag("--no-fork")->description("disable the separate session process")->group("Debug");
	auto no_publish = app.add_flag("--no-publish-service")->description("disable publishing the service through avahi");
	auto no_encrypt = app.add_flag("--no-encrypt")->description("disable encryption")->group("Debug");
#if WIVRN_FEATURE_DEBUG_GUI
	auto debug_gui = app.add_flag("--debug-gui")->description("show the debug GUI")->group("Debug");
#endif

	CLI11_PARSE(app, argc, argv);

	if (*version_flag)
	{
		std::cout << "WiVRn version " << wivrn::display_version() << std::endl;
		return 0;
	}

	if (not config_file.empty())
		configuration::set_config_file(config_file);

	if (!session_fds.empty())
	{
		try
		{
			listen_socket = session_fds[2];
			wivrn_ipc_socket_monado.emplace(session_fds[1]);
			fd_base bootstrap{session_fds[3]};
			std::string settings;
			char buffer[128];
			ssize_t count;
			while ((count = read(bootstrap, buffer, sizeof(buffer))) > 0)
				settings.append(buffer, size_t(count));
			if (count < 0)
				throw std::system_error(errno, std::generic_category());
			auto value = nlohmann::json::parse(settings);
			auto state = wivrn_connection::encryption_state(value.at("state").get<int>());
			connection = std::make_unique<wivrn_connection>(std::stop_token{}, state, value.at("pin").get<std::string>(), TCP(session_fds[0]));
			run_server(configuration());
		}
		catch (const wivrn::incorrect_pin &)
		{
			return 73;
		}
		catch (const std::exception & e)
		{
			std::cerr << "Session failed: " << e.what() << std::endl;
			return EXIT_FAILURE;
		}
	}

	if (*early_active_runtime)
	{
		do_active_runtime = false;
		runtime_setter.emplace();
	}
	else
		do_active_runtime = not *no_active_runtime;

	do_fork = not *no_fork;
	if (*no_encrypt)
		enc_state = wivrn_connection::encryption_state::disabled;

	if (*no_publish)
		publication = wivrn::service_publication::none;
	else
		publication = configuration().publication;

#if WIVRN_FEATURE_DEBUG_GUI
	show_debug_gui = bool(*debug_gui);
#endif

	try
	{
		return inner_main(argc, argv, not *no_instructions);
	}
	catch (std::system_error & e)
	{
		std::cerr << e.what() << std::endl;
		if (e.code().category() == avahi_error_category())
			return wivrn_exit_code::cannot_connect_to_avahi;
	}
	catch (std::exception & e)
	{
		std::cerr << e.what() << std::endl;
		return wivrn_exit_code::unknown_error;
	}
}
