#include "modio/modio_service.h"

#include "modio/modio_errors.h"

#include "core/foundation/diagnostics/log.h"
#include "core/foundation/diagnostics/profiler.h"

#include <string>
#include <utility>
#include <vector>

#if defined(__ANDROID__)
#include "modio/modio_android.h"
#endif

namespace nxm::modio {
namespace {

const nx::log::Category log_modio = nx::log::category("modio");

[[nodiscard]] nx::string_view event_name(
    const Modio::ModManagementEvent::EventType type) noexcept {
  switch (type) {
  case Modio::ModManagementEvent::EventType::BeginInstall:
    return "installing";
  case Modio::ModManagementEvent::EventType::Installed:
    return "installed";
  case Modio::ModManagementEvent::EventType::BeginUpdate:
    return "updating";
  case Modio::ModManagementEvent::EventType::Updated:
    return "updated";
  case Modio::ModManagementEvent::EventType::BeginUninstall:
    return "uninstalling";
  case Modio::ModManagementEvent::EventType::Uninstalled:
    return "uninstalled";
  case Modio::ModManagementEvent::EventType::BeginUpload:
    return "uploading";
  case Modio::ModManagementEvent::EventType::Uploaded:
    return "uploaded";
  }
  // Not dead: a future SDK can add an event this build has never heard of.
  return "unknown";
}

void forward_sdk_log(const Modio::LogLevel level, const std::string &message) {
  switch (level) {
  case Modio::LogLevel::Trace:
  case Modio::LogLevel::Detailed:
    nx::logd(log_modio, "{}", message);
    break;
  case Modio::LogLevel::Info:
    nx::logi(log_modio, "{}", message);
    break;
  case Modio::LogLevel::Warning:
    nx::logw(log_modio, "{}", message);
    break;
  case Modio::LogLevel::Error:
    nx::loge(log_modio, "{}", message);
    break;
  }
}

}

Service::~Service() {
  *m_self = nullptr;
  if (m_phase == Phase::Ready || m_phase == Phase::Initializing ||
      m_phase == Phase::ShuttingDown)
    nx::logw(log_modio,
             "service destroyed without shutdown() completing first");
}

void Service::initialize(const ServiceConfig &config) {
  if (m_phase != Phase::Idle && m_phase != Phase::Failed) {
    nx::logw(log_modio, "initialize() called while already active");
    return;
  }
  m_phase = Phase::Initializing;
  m_mod_management_enabled = false;
  m_shutdown_requested = false;
  Modio::SetLogCallback(forward_sdk_log);
#if defined(__ANDROID__)
  // Must precede InitializeAsync: the SDK's own file service reaches straight
  // into JNI for its storage paths and has no null check to fall back on.
  if (!initialize_android_backend()) {
    m_phase = Phase::Failed;
    m_last_error = not_ready_error();
    return;
  }
#endif
  const Modio::Environment environment = config.test_environment
                                             ? Modio::Environment::Test
                                             : Modio::Environment::Live;
  Modio::InitializeAsync(
      Modio::InitializeOptions(
          Modio::GameID(config.game_id),
          Modio::ApiKey(std::string(config.api_key.view())), environment,
          Modio::Portal::None, std::string(config.session_id.view())),
      [self = m_self](const Modio::ErrorCode ec) {
        Service *const service = *self;
        if (service == nullptr)
          return;
        service->m_last_error = ec;
        service->m_phase = ec ? Phase::Failed : Phase::Ready;
        if (ec) {
          nx::loge(log_modio, "initialize failed: {}", ec.message());
          service->m_shutdown_requested = false;
        } else {
          nx::logi(log_modio, "initialized");
        }
      });
}

void Service::shutdown() {
  if (m_phase == Phase::Idle) {
    return;
  }
  if (m_phase == Phase::Failed) {
    m_phase = Phase::Idle;
    return;
  }
  if (m_phase == Phase::Initializing) {
    m_shutdown_requested = true;
    return;
  }
  if (m_phase != Phase::Ready)
    return;
  if (m_mod_management_enabled)
    disable_mod_management();
  m_phase = Phase::ShuttingDown;
  Modio::ShutdownAsync([self = m_self](const Modio::ErrorCode ec) {
    Service *const service = *self;
    if (service == nullptr)
      return;
    service->m_last_error = ec;
    if (ec)
      nx::loge(log_modio, "shutdown failed: {}", ec.message());
    service->m_phase = Phase::Idle;
  });
}

void Service::pump() {
  if (m_phase == Phase::Idle)
    return;
  NX_PROFILE_ZONE("modio::run_pending_handlers");
  m_last_pump = std::chrono::steady_clock::now();
  Modio::RunPendingHandlers();
  // ShutdownAsync cannot be called from inside the SDK's own callback.
  if (m_phase == Phase::Ready && std::exchange(m_shutdown_requested, false))
    shutdown();
}

bool pump_due(const Phase phase, const bool work_in_flight,
              const std::chrono::steady_clock::duration since_pump) noexcept {
  switch (phase) {
  case Phase::Idle:
    return false;
  case Phase::Failed:
    return work_in_flight;
  case Phase::Initializing:
  case Phase::ShuttingDown:
    return true;
  case Phase::Ready:
    break;
  }
  return work_in_flight || since_pump >= IDLE_PUMP_INTERVAL;
}

bool Service::pump_due(const std::chrono::steady_clock::time_point now) const {
  const bool work_in_flight = pending_operations() != 0 ||
                              m_shutdown_requested ||
                              (ready() && Modio::IsModManagementBusy());
  return modio::pump_due(m_phase, work_in_flight, now - m_last_pump);
}

bool Service::authenticated() const {
  return ready() && Modio::QueryUserProfile().has_value();
}

bool Service::enable_mod_management() {
  if (!ready())
    return false;
  if (m_mod_management_enabled)
    return true;
  const Modio::ErrorCode ec = Modio::EnableModManagement(
      [self = m_self](const Modio::ModManagementEvent event) {
        if (Service *const service = *self)
          service->on_mod_management_event(event);
      });
  if (ec) {
    nx::loge(log_modio, "cannot enable mod management: {}", ec.message());
    return false;
  }
  m_mod_management_enabled = true;
  return true;
}

void Service::disable_mod_management() {
  if (!m_mod_management_enabled)
    return;
  Modio::DisableModManagement();
  m_mod_management_enabled = false;
}

bool Service::mod_management_busy() const {
  return ready() && Modio::IsModManagementBusy();
}

bool Service::sdk_mod_management_enabled() const {
  return ready() && Modio::IsModManagementEnabled();
}

void Service::set_log_level(const Modio::LogLevel level) {
  Modio::SetLogLevel(level);
}

void Service::on_mod_management_event(const Modio::ModManagementEvent event) {
  const auto mod_id = static_cast<Modio::ModID::UnderlyingType>(event.ID);
  if (event.Status)
    nx::logw(log_modio, "mod {} {} failed: {}", mod_id, event_name(event.Event),
             event.Status.message());
  else
    nx::logi(log_modio, "mod {} {}", mod_id, event_name(event.Event));
}

std::function<void(Modio::ErrorCode)>
Service::tracked(std::function<void(Modio::ErrorCode)> on_done) {
  m_last_op_error.clear();
  return [self = m_self,
          running = nx::make_shared<detail::PendingOperation>(m_running),
          on_done = std::move(on_done)](const Modio::ErrorCode ec) {
    running->settle();
    if (Service *const service = *self)
      service->m_last_op_error = ec ? nx::string(ec.message()) : nx::string();
    if (on_done)
      on_done(ec);
  };
}

void Service::fail_not_ready(
    const std::function<void(Modio::ErrorCode)> &on_done) {
  const Modio::ErrorCode ec = not_ready_error();
  m_last_op_error = nx::string(ec.message());
  if (on_done)
    on_done(ec);
}

void Service::request_email_code(
    const nx::string_view email,
    std::function<void(Modio::ErrorCode)> on_done) {
  if (!ready())
    return fail_not_ready(on_done);
  Modio::RequestEmailAuthCodeAsync(Modio::EmailAddress(std::string(email)),
                                   track(tracked(std::move(on_done))));
}

void Service::authenticate_email_code(
    const nx::string_view code, std::function<void(Modio::ErrorCode)> on_done) {
  if (!ready())
    return fail_not_ready(on_done);
  Modio::AuthenticateUserEmailAsync(Modio::EmailAuthCode(std::string(code)),
                                    track(tracked(std::move(on_done))));
}

void Service::verify_authentication(
    std::function<void(Modio::ErrorCode)> on_done) {
  if (!ready())
    return fail_not_ready(on_done);
  Modio::VerifyUserAuthenticationAsync(track(tracked(std::move(on_done))));
}

void Service::subscribe(const Modio::ModID id, const bool include_dependencies,
                        std::function<void(Modio::ErrorCode)> on_done) {
  if (!ready() || !m_mod_management_enabled)
    return fail_not_ready(on_done);
  Modio::SubscribeToModAsync(id, include_dependencies,
                             track(tracked(std::move(on_done))));
}

void Service::unsubscribe(const Modio::ModID id,
                          std::function<void(Modio::ErrorCode)> on_done) {
  if (!ready() || !m_mod_management_enabled)
    return fail_not_ready(on_done);
  Modio::UnsubscribeFromModAsync(id, track(tracked(std::move(on_done))));
}

void Service::fetch_external_updates(
    std::function<void(Modio::ErrorCode)> on_done) {
  if (!ready())
    return fail_not_ready(on_done);
  Modio::FetchExternalUpdatesAsync(track(tracked(std::move(on_done))));
}

std::map<Modio::ModID, Modio::ModCollectionEntry> Service::subscriptions() const {
  return ready() ? Modio::QueryUserSubscriptions()
                 : std::map<Modio::ModID, Modio::ModCollectionEntry>{};
}

std::map<Modio::ModID, Modio::ModCollectionEntry>
Service::installations(const bool include_outdated) const {
  return ready() ? Modio::QueryUserInstallations(include_outdated)
                 : std::map<Modio::ModID, Modio::ModCollectionEntry>{};
}

void Service::search_mods(
    const nx::string_view name_contains, const usize start_index,
    const usize count,
    std::function<void(Modio::ErrorCode, Modio::Optional<Modio::ModInfoList>)>
        on_done,
    const std::span<const nx::string> with_tags,
    const std::span<const nx::string> without_tags, const SearchOrder order) {
  if (!ready()) {
    if (on_done)
      on_done(not_ready_error(), {});
    return;
  }
  Modio::FilterParams filter;
  filter.IndexedResults(start_index, count);
  filter.SortBy(order.field, order.direction);
  if (!name_contains.empty())
    filter.NameContains(std::string(name_contains));
  const auto tags = [](const std::span<const nx::string> from) {
    std::vector<std::string> out;
    out.reserve(from.size());
    for (const nx::string &tag : from)
      out.emplace_back(tag.data(), tag.size());
    return out;
  };
  if (!with_tags.empty())
    filter.WithTags(tags(with_tags));
  if (!without_tags.empty())
    filter.WithoutTags(tags(without_tags));
  Modio::ListAllModsAsync(filter, track(std::move(on_done)));
}

void Service::get_mod_info(
    const Modio::ModID id,
    std::function<void(Modio::ErrorCode, Modio::Optional<Modio::ModInfo>)>
        on_done) {
  if (!ready()) {
    if (on_done)
      on_done(not_ready_error(), {});
    return;
  }
  Modio::GetModInfoAsync(id, track(std::move(on_done)));
}

Modio::Optional<std::string> Service::installed_mod_path(const Modio::ModID id) const {
  if (!ready())
    return {};
  const std::map<Modio::ModID, Modio::ModCollectionEntry> installed =
      Modio::QueryUserInstallations(true);
  const auto it = installed.find(id);
  if (it == installed.end())
    return {};
  return it->second.GetPath();
}

bool Service::is_subscribed(const Modio::ModID id) const {
  if (!ready())
    return false;
  const std::map<Modio::ModID, Modio::ModCollectionEntry> subscribed =
      Modio::QueryUserSubscriptions();
  return subscribed.find(id) != subscribed.end();
}

bool Service::is_installed(const Modio::ModID id) const {
  if (!ready())
    return false;
  const std::map<Modio::ModID, Modio::ModCollectionEntry> installed =
      Modio::QueryUserInstallations(true);
  return installed.find(id) != installed.end();
}

}
