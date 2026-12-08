/*
 *
 * Copyright 2021-2025 Software Radio Systems Limited
 *
 * This file is part of srsRAN.
 *
 * srsRAN is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, either version 3 of
 * the License, or (at your option) any later version.
 *
 * srsRAN is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * A copy of the GNU Affero General Public License can be found in
 * the LICENSE file in the top-level directory of this distribution
 * and at http://www.gnu.org/licenses/.
 *
 */

#include "e2_entity.h"
#include "e2_impl.h"
#include "e2_subscription_manager_impl.h"
#include "srsran/e2/e2.h"

using namespace srsran;
using namespace asn1::e2ap;

e2_entity::e2_entity(e2_agent_dependencies&& dependencies) :
  logger(*dependencies.logger), cfg(dependencies.cfg), task_exec(*dependencies.task_exec), main_ctrl_loop(128)
{
  e2sm_mngr         = std::make_unique<e2sm_manager>(logger);
  subscription_mngr = std::make_unique<e2_subscription_manager_impl>(*e2sm_mngr);

  for (auto& e2sm_module : dependencies.e2sm_modules) {
    auto [ran_func_id, oid, packer, interface] = std::move(e2sm_module);
    e2sm_handlers.push_back(std::move(packer));
    e2sm_mngr->add_e2sm_service(oid, std::move(interface));
    subscription_mngr->add_ran_function_oid(ran_func_id, oid);
  }

  reconnect_timer = dependencies.timers->create_timer();

  e2ap = std::make_unique<e2_impl>(logger,
                                   cfg,
                                   *this,
                                   *dependencies.timers,
                                   *dependencies.e2_client,
                                   *subscription_mngr,
                                   *e2sm_mngr,
                                   *dependencies.task_exec);
}

void e2_entity::start()
{
  // Connect and run the E2 Setup on the E2 executor. A RIC that isn't reachable no longer aborts the gNB: the
  // connection is retried every reconnect_period until it succeeds.
  if (not task_exec.execute([this]() { connect_and_setup(); })) {
    report_fatal_error("Unable to initiate E2AP connection procedure");
  }
}

void e2_entity::connect_and_setup()
{
  if (stopping) {
    return;
  }

  // Create e2ap (sctp) connection to RIC.
  if (not e2ap->handle_e2_tnl_connection_request()) {
    logger.warning("Could not connect to the Near-RT RIC. Retrying in {} ms", reconnect_period.count());
    fmt::print("E2: could not connect to the Near-RT RIC. Retrying in {} ms\n", reconnect_period.count());
    schedule_reconnect();
    return;
  }

  main_ctrl_loop.schedule([this](coro_context<async_task<void>>& ctx) {
    CORO_BEGIN(ctx);

    // Send E2AP Setup Request and await for E2AP setup response.
    CORO_AWAIT(e2ap->start_initial_e2_setup_routine());

    CORO_RETURN();
  });
}

void e2_entity::schedule_reconnect()
{
  if (stopping) {
    return;
  }
  reconnect_timer.set(reconnect_period, [this](timer_id_t /*tid*/) { connect_and_setup(); });
  reconnect_timer.run();
}

void e2_entity::stop()
{
  if (not task_exec.execute([this]() {
        stopping = true;
        reconnect_timer.stop();
        main_ctrl_loop.schedule([this](coro_context<async_task<void>>& ctx) {
          CORO_BEGIN(ctx);

          // Remove the E2 TNL association, if any.
          CORO_AWAIT(e2ap->handle_e2_disconnection_request());

          CORO_RETURN();
        });
      })) {
    report_fatal_error("Unable to initiate E2AP disconnection procedure");
  }
}

void e2_entity::on_e2_disconnection()
{
  logger.info("E2 connection was closed.");
  // TODO: notify all components about the E2 disconnection (e.g., stop running indication procedures).
  subscription_mngr->stop();

  // Reconnect: the RIC may come back (e.g. after a restart). A new E2 Setup follows the new connection.
  if (not stopping) {
    logger.warning("E2 connection to the Near-RT RIC lost. Reconnecting every {} ms", reconnect_period.count());
    fmt::print("E2: connection to the Near-RT RIC lost. Reconnecting every {} ms\n", reconnect_period.count());
    schedule_reconnect();
  }
}
