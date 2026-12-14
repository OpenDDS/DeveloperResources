#include "ControllerSelector.h"

#include <sstream>

ControllerSelector::ControllerSelector(const tms::Identity& device_id, ACE_Reactor* reactor)
  : TimerHandler(reactor)
  , ControllerCallbacks(lock_)
  , Configurable("TMS_SELECTOR")
  , device_id_(device_id)
{
}

ControllerSelector::~ControllerSelector()
{
}

bool ControllerSelector::got_config(const std::string& name, const OpenDDS::DCPS::ConfigPair& pair)
{
  if (name == "DEBUG") {
    bool tmp;
    if (convert_bool(pair, tmp)) {
      set_debug(tmp);
    }
    return true;
  }
  return false;
}

void ControllerSelector::set_debug(bool value)
{
  Guard g(lock_);
  debug_ = value;
}

void ControllerSelector::got_heartbeat(const tms::Heartbeat& hb)
{
  Guard g(lock_);
  auto it = all_controllers_.find(hb.deviceId());
  if (it != all_controllers_.end()) {
    if (debug_) {
      ACE_DEBUG((LM_DEBUG, "(%P|%t) ControllerSelector::got_heartbeat: from mc \"%C\"\n",
        hb.deviceId().c_str()));
    }

    it->second = Clock::now(); // Update last heartbeat
    cancel<NoControllers>();

    if (selected_.empty()) {
      if (!this->get_timer<NewController>()->active()) {
        schedule_once(NewController{hb.deviceId()}, new_active_controller_delay);
      }
    } else if (is_selected(hb.deviceId())) {
      cancel<LostController>();
      // The next deadline is a full heartbeat_deadline from this heartbeat. (reschedule() would keep
      // the delay select() gave the timer: short of the deadline by the age of the heartbeat the
      // controller was selected on.)
      cancel<MissedHeartbeat>();
      schedule_once(MissedHeartbeat{}, heartbeat_deadline);
    }
  } else if (debug_) {
    ACE_DEBUG((LM_DEBUG, "(%P|%t) ControllerSelector::got_heartbeat: from unknown \"%C\"\n",
      hb.deviceId().c_str()));
  }
}

void ControllerSelector::got_device_info(const tms::DeviceInfo& di)
{
  Guard g(lock_);
  // We don't know from the heartbeat what's a controller, so we have to
  // insert entries for all_controllers_ here.
  // TODO: Are these supposed to be removed somehow?
  if (di.role() == tms::DeviceRole::ROLE_MICROGRID_CONTROLLER &&
      !all_controllers_.count(di.deviceId())) {
    // No heartbeat from it yet: not available until one comes (see available())
    all_controllers_[di.deviceId()] = TimePoint::min();
    prioritized_controllers_.insert(PrioritizedController(di));
  }
}

void ControllerSelector::timer_fired(Timer<NewController>& timer)
{
  Guard g(lock_);
  const auto& mc_id = timer.arg.id;

  if (debug_) {
    ACE_DEBUG((LM_DEBUG, "(%P|%t) ControllerSelector::timed_event(NewController): "
      "triggered by \"%C\" heartbeat\n", mc_id.c_str()));
  }

  if (all_controllers_.find(mc_id) == all_controllers_.end()) {
    ACE_ERROR((LM_ERROR, "(%P|%t) ERROR: ControllerSelector::timed_event(NewController): Controller \"%C\" not found!\n",
               mc_id.c_str()));
    return;
  }

  // Select the highest priority controller from the list of available controllers.
  // The TMS spec doesn't specify this, and an implementation may select the controller
  // associated with this timer. However, that could cause different controllers to be
  // selected by different devices, since each device may receive the first heartbeat from
  // a different controller and thus select a different controller when the timer expires.
  select_controller();
}

void ControllerSelector::timer_fired(Timer<MissedHeartbeat>& timer)
{
  Guard g(lock_);
  const auto& timer_id = timer.id;
  if (debug_) {
    ACE_DEBUG((LM_DEBUG, "(%P|%t) ControllerSelector::timed_event(MissedHeartbeat): "
      "\"%C\". Timer id: %d\n", selected_.c_str(), timer_id));
  }
  if (missed_heartbeat_callback_) {
    missed_heartbeat_callback_(selected_);
  }
  schedule_once(LostController{}, lost_active_controller_delay);

  // Start a No MC timer if the device has missed heartbeats from all MCs: from every other one, as
  // the selected one has just missed its deadline (whatever the age of its last heartbeat reads now)
  const TimePoint now = Clock::now();
  bool no_avail_mc = true;
  for (const auto& pair : all_controllers_) {
    Sec age(0);
    if (pair.first != selected_ && available(pair.second, now, age)) {
      no_avail_mc = false;
      break;
    }
  }

  if (no_avail_mc) {
    schedule_once(NoControllers{}, no_controllers_delay);
  }
}

void ControllerSelector::timer_fired(Timer<LostController>&)
{
  Guard g(lock_);
  ACE_DEBUG((LM_INFO, "(%P|%t) INFO: ControllerSelector::timed_event(LostController): "
    "\"%C\"\n", selected_.c_str()));
  if (lost_controller_callback_) {
    lost_controller_callback_(selected_);
  }
  selected_.clear();

  // Select a new controller if possible. If there are no recent controllers
  // and we don't hear from another, the NoControllers timer will fire.
  select_controller();
}

void ControllerSelector::timer_fired(Timer<NoControllers>&)
{
  Guard g(lock_);
  ACE_ERROR((LM_WARNING, "(%P|%t) WARNING: ControllerSelector::timed_event(NoControllers)\n"));
  if (no_controllers_callback_) {
    no_controllers_callback_();
  }
  // TODO: CONFIG_ON_COMMS_LOSS
}

// Select a new controller at start up,
// or when a device loses its active controller and has to select a new one.
bool ControllerSelector::select_controller()
{
  const TimePoint now = Clock::now();

  // Select an available controller with smallest identity alphabetically
  for (auto it = prioritized_controllers_.begin(); it != prioritized_controllers_.end(); ++it) {
    auto mc_info = all_controllers_.find(it->id);
    const auto& id = mc_info->first;
    // TMS spec doesn't specify this. But it should make sure the controller is still available
    // i.e., last heartbeat received within 3 seconds.
    Sec last_hb(0);
    if (available(mc_info->second, now, last_hb)) {
      select(mc_info->first, last_hb);
      break;
    } else if (debug_) {
      if (mc_info->second == TimePoint::min()) {
        ACE_DEBUG((LM_DEBUG, "(%P|%t) ControllerSelector::select_controller: \"%C\" has sent no heartbeat\n",
          id.c_str()));
      } else {
        std::ostringstream oss;
        oss << (last_hb - heartbeat_deadline).count();
        ACE_DEBUG((LM_DEBUG, "(%P|%t) ControllerSelector::select_controller: \"%C\" missed heatbeat by %Cs\n",
          id.c_str(), oss.str().c_str()));
      }
    }
  }
  return false;
}

bool ControllerSelector::available(TimePoint last_hb, TimePoint now, Sec& age)
{
  // A controller known only from its DeviceInfo has never been heard (and now - TimePoint::min()
  // would overflow, to an age that looks recent)
  if (last_hb == TimePoint::min()) {
    return false;
  }
  age = std::chrono::duration_cast<Sec>(now - last_hb);
  return age < heartbeat_deadline;
}

void ControllerSelector::select(const tms::Identity& id, Sec last_hb)
{
  ACE_DEBUG((LM_INFO, "(%P|%t) INFO: ControllerSelector::select: \"%C\"\n", id.c_str()));
  selected_ = id;
  if (new_controller_callback_) {
    new_controller_callback_(selected_);
  }
  send_controller_state();
  schedule_once(MissedHeartbeat{}, heartbeat_deadline - last_hb);
}

void ControllerSelector::send_controller_state()
{
  tms::ActiveMicrogridControllerState amcs;
  amcs.deviceId() = device_id_;
  if (!selected_.empty()) {
    amcs.masterId() = selected_;
  }

  const DDS::ReturnCode_t rc = amcs_dw_->write(amcs, DDS::HANDLE_NIL);
  if (rc != DDS::RETCODE_OK) {
    ACE_ERROR((LM_WARNING, "(%P|%t) WARNING: ControllerSelector::send_controller_state: write ActiveMicrogridControllerState failed\n"));
  }
}
