#pragma once

// Workday anti-corruption adapter: Human_Resources Get_Workers (SOAP, namespace
// urn:com.workday/bsvc) <-> Worker.
//
// Inbound reads a Get_Workers_Response, with or without its SOAP envelope; a SOAP Fault is
// reported as soap_fault. Each wd:Worker becomes one event:
//   Worker_Reference ID[Employee_ID] / Worker_ID     -> employee_number and identity key
//   Legal_Name_Data/Name_Detail_Data First/Last_Name -> given_name, family_name
//   Email_Address_Data with usage type WORK          -> work_email (other usages are ignored)
//   primary Worker_Job_Data/Position_Data            -> job_title, and the business site's
//                                                       Country_Reference ID[ISO_3166-1_Alpha-2_Code]
//   Worker_Status_Data Hire_Date, Termination_Date,
//     Terminated / On_Leave / Active                 -> status (terminated > on leave > active)
//   Worker_Organization_Data of type COST_CENTER     -> cost_center (its Organization_Code)
//   Response_Filter/As_Of_Entry_DateTime             -> occurred_at (else the receive time)
// Workday writes xsd:dates with zones ("2020-01-15-08:00"); the date part is the HR date.
//
// Outbound renders the Worker as a Get_Workers_Response document with the same structure
// (the payload used by Workday Studio / EIB integrations and by the round-trip tests).
// Changing workers inside Workday is done through business-process operations (Hire_Employee,
// Change_Job, ...), which this adapter does not issue.

#include "blackbox/adapters/cdm.hpp"
#include "blackbox/adapters/identity.hpp"

#include <string>
#include <string_view>

namespace blackbox::adapters::workday {

[[nodiscard]] Inbound workers_from_get_workers(std::string_view xml, IdentityMap& ids, Timestamp received_at);
[[nodiscard]] Translated<std::string> worker_to_get_workers(const Worker& worker, const IdentityMap& ids);

}  // namespace blackbox::adapters::workday
