#include "blackbox/adapters/workday.hpp"

#include "read.hpp"

namespace blackbox::adapters::workday {

namespace {

using detail::Need;
using detail::XmlFields;

constexpr const char* kSoapNs = "http://schemas.xmlsoap.org/soap/envelope/";
constexpr const char* kWorkdayNs = "urn:com.workday/bsvc";

/// The text of the first wd:ID child of `reference` whose wd:type is `type`.
std::optional<std::string> id_of_type(const xml::Element* reference, std::string_view type) {
    if (reference == nullptr) {
        return std::nullopt;
    }
    for (const xml::Element* id : reference->children_named("ID")) {
        const std::string* t = id->attribute("type");
        if (t != nullptr && *t == type && !id->trimmed_text().empty()) {
            return std::string(id->trimmed_text());
        }
    }
    return std::nullopt;
}

std::optional<Event> worker(const xml::Element& w, const std::string& path, Timestamp occurred, IdentityMap& ids,
                            Issues& issues) {
    const xml::Element* data = w.child("Worker_Data");
    if (data == nullptr) {
        add_error(issues, "missing_field", path + "/Worker_Data", "a worker needs Worker_Data");
        return std::nullopt;
    }
    const std::string dpath = path + "/Worker_Data";
    Worker k;
    std::optional<std::string> employee = id_of_type(w.child("Worker_Reference"), "Employee_ID");
    if (!employee) {
        employee = XmlFields(data, dpath, issues).text("Worker_ID", Need::required);
    }

    const std::string npath = dpath + "/Personal_Data/Name_Data/Legal_Name_Data/Name_Detail_Data";
    const XmlFields name(data->find({"Personal_Data", "Name_Data", "Legal_Name_Data", "Name_Detail_Data"}), npath, issues);
    k.given_name = name.text("First_Name", Need::required).value_or(std::string());
    k.family_name = name.text("Last_Name", Need::required).value_or(std::string());

    if (const xml::Element* contact = data->find({"Personal_Data", "Contact_Data"})) {
        const std::vector<const xml::Element*> emails = contact->children_named("Email_Address_Data");
        for (std::size_t i = 0; i < emails.size(); ++i) {
            const xml::Element* usage = emails[i]->find({"Usage_Data", "Type_Data", "Type_Reference"});
            if (id_of_type(usage, "Communication_Usage_Type_ID") != "WORK") {
                continue;
            }
            const XmlFields e(emails[i], dpath + "/Personal_Data/Contact_Data/Email_Address_Data[" + std::to_string(i) + "]",
                              issues);
            if (const std::optional<std::string> address = e.text("Email_Address", Need::required)) {
                k.work_email = EmailAddress::parse(*address);
                if (!k.work_email) {
                    e.error("invalid_email", "Email_Address", "'" + *address + "' is not an email address");
                }
            }
            break;
        }
    }

    const xml::Element* employment = data->child("Employment_Data");
    const std::string epath = dpath + "/Employment_Data";
    const xml::Element* job = nullptr;
    if (employment != nullptr) {
        for (const xml::Element* j : employment->children_named("Worker_Job_Data")) {
            const std::string* primary = j->attribute("Primary_Job");
            if (job == nullptr || (primary != nullptr && *primary == "1")) {
                job = j;
            }
        }
    }
    if (job == nullptr) {
        add_error(issues, "missing_field", epath + "/Worker_Job_Data", "a worker needs a job");
    } else {
        const xml::Element* position = job->child("Position_Data");
        k.job_title = XmlFields(position, epath + "/Worker_Job_Data/Position_Data", issues).text_or_empty("Position_Title");
        const xml::Element* country_ref =
            position != nullptr ? position->find({"Business_Site_Summary_Data", "Address_Data", "Country_Reference"}) : nullptr;
        const std::string cpath = epath + "/Worker_Job_Data/Position_Data/Business_Site_Summary_Data/Address_Data/Country_Reference";
        if (const std::optional<std::string> code = id_of_type(country_ref, "ISO_3166-1_Alpha-2_Code")) {
            if (const std::optional<CountryCode> c = CountryCode::parse(*code)) {
                k.work_country = *c;
            } else {
                add_error(issues, "invalid_country", cpath, "'" + *code + "' is not an ISO 3166-1 alpha-2 code");
            }
        } else {
            add_error(issues, "missing_field", cpath, "no ISO_3166-1_Alpha-2_Code country for the work site");
        }
    }

    const XmlFields status(employment != nullptr ? employment->child("Worker_Status_Data") : nullptr,
                           epath + "/Worker_Status_Data", issues);
    if (const std::optional<Date> hire = status.xsd_date("Hire_Date", Need::required)) {
        k.hire_date = *hire;
    }
    const bool terminated = status.xsd_boolean("Terminated", Need::optional).value_or(false);
    const bool on_leave = status.xsd_boolean("On_Leave", Need::optional).value_or(false);
    const bool active = status.xsd_boolean("Active", Need::optional).value_or(false);
    if (terminated) {
        k.status = EmploymentStatus::terminated;
        k.termination_date = status.xsd_date("Termination_Date", Need::required);
    } else if (on_leave) {
        k.status = EmploymentStatus::on_leave;
    } else if (active) {
        k.status = EmploymentStatus::active;
    } else {
        status.error("unsupported_value", "Active", "the worker is neither active, on leave, nor terminated");
    }

    if (const xml::Element* orgs = data->child("Organization_Data")) {
        for (const xml::Element* wo : orgs->children_named("Worker_Organization_Data")) {
            const xml::Element* org = wo->child("Organization_Data");
            if (org != nullptr &&
                id_of_type(org->child("Organization_Type_Reference"), "Organization_Type_ID") == "COST_CENTER") {
                k.cost_center = std::string(org->child("Organization_Code") != nullptr
                                                ? org->child("Organization_Code")->trimmed_text()
                                                : std::string_view());
                break;
            }
        }
    }

    if (!employee || has_errors(issues)) {
        return std::nullopt;
    }
    k.employee_number = *employee;
    const auto id = detail::canonical_id<WorkerId>(ids, EntityType::worker, SourceSystem::workday, *employee, issues, path);
    if (!id) {
        return std::nullopt;
    }
    k.id = *id;
    detail::validate_into(k, path, issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(k, SourceRef{SourceSystem::workday, "Get_Workers", *employee}, occurred);
}

xml::Element& id_element(xml::Element& parent, std::string_view type, std::string value) {
    xml::Element& id = parent.add("wd:ID", std::move(value));
    id.set("wd:type", std::string(type));
    return id;
}

}  // namespace

Inbound workers_from_get_workers(std::string_view text, IdentityMap& ids, Timestamp received_at) {
    Inbound out;
    const std::optional<xml::Element> root = detail::parse_xml_document(text, out.issues);
    if (!root) {
        return out;
    }
    const xml::Element* response = &*root;
    std::string path;
    if (root->local_name() == "Envelope") {
        const xml::Element* body = root->child("Body");
        if (body == nullptr) {
            add_error(out.issues, "malformed_document", "/Envelope", "a SOAP envelope needs a Body");
            return out;
        }
        if (const xml::Element* fault = body->child("Fault")) {
            const xml::Element* message = fault->child("faultstring");
            add_error(out.issues, "soap_fault", "/Envelope/Body/Fault",
                      message != nullptr ? std::string(message->trimmed_text()) : std::string("SOAP fault"));
            return out;
        }
        response = body->child("Get_Workers_Response");
        path = "/Envelope/Body";
    }
    if (response == nullptr || response->local_name() != "Get_Workers_Response") {
        add_error(out.issues, "malformed_document", path, "not a Get_Workers_Response");
        return out;
    }
    path += "/Get_Workers_Response";
    Timestamp occurred = received_at;
    if (const xml::Element* filter = response->child("Response_Filter")) {
        const XmlFields f(filter, path + "/Response_Filter", out.issues);
        if (const std::optional<std::string> as_of = f.text("As_Of_Entry_DateTime", Need::optional)) {
            if (const std::optional<Timestamp> t = Timestamp::parse_iso8601(*as_of)) {
                occurred = *t;
            } else {
                f.error("invalid_timestamp", "As_Of_Entry_DateTime", "'" + *as_of + "' is not a timestamp with an offset");
                return out;
            }
        }
    }
    const xml::Element* data = response->child("Response_Data");
    if (data == nullptr) {
        return out;  // a response with no workers
    }
    const std::vector<const xml::Element*> workers = data->children_named("Worker");
    for (std::size_t i = 0; i < workers.size(); ++i) {
        Issues record;
        std::optional<Event> event =
            worker(*workers[i], path + "/Response_Data/Worker[" + std::to_string(i) + "]", occurred, ids, record);
        const bool failed = has_errors(record) || !event;
        detail::merge_issues(out.issues, record);
        if (failed) {
            ++out.rejected;
        } else {
            out.events.push_back(std::move(*event));
        }
    }
    return out;
}

Translated<std::string> worker_to_get_workers(const Worker& k, const IdentityMap& ids) {
    Translated<std::string> out;
    out.issues = validate(k);
    if (has_errors(out.issues)) {
        return out;
    }
    const std::string employee =
        ids.external_key(EntityType::worker, k.id.value(), SourceSystem::workday).value_or(k.employee_number);

    xml::Element envelope;
    envelope.name = "env:Envelope";
    envelope.set("xmlns:env", kSoapNs);
    xml::Element& response = envelope.add("env:Body").add("wd:Get_Workers_Response");
    response.set("xmlns:wd", kWorkdayNs);
    response.set("wd:version", "v42.0");
    xml::Element& w = response.add("wd:Response_Data").add("wd:Worker");
    id_element(w.add("wd:Worker_Reference"), "Employee_ID", employee);
    xml::Element& data = w.add("wd:Worker_Data");
    data.add("wd:Worker_ID", employee);

    xml::Element& personal = data.add("wd:Personal_Data");
    xml::Element& name = personal.add("wd:Name_Data").add("wd:Legal_Name_Data").add("wd:Name_Detail_Data");
    name.add("wd:First_Name", k.given_name);
    name.add("wd:Last_Name", k.family_name);
    if (k.work_email) {
        xml::Element& email = personal.add("wd:Contact_Data").add("wd:Email_Address_Data");
        email.add("wd:Email_Address", k.work_email->value());
        xml::Element& usage = email.add("wd:Usage_Data");
        usage.set("wd:Public", "1");
        xml::Element& type = usage.add("wd:Type_Data");
        type.set("wd:Primary", "1");
        id_element(type.add("wd:Type_Reference"), "Communication_Usage_Type_ID", "WORK");
    }

    xml::Element& employment = data.add("wd:Employment_Data");
    xml::Element& job = employment.add("wd:Worker_Job_Data");
    job.set("wd:Primary_Job", "1");
    xml::Element& position = job.add("wd:Position_Data");
    position.add("wd:Position_Title", k.job_title);
    id_element(position.add("wd:Business_Site_Summary_Data").add("wd:Address_Data").add("wd:Country_Reference"),
               "ISO_3166-1_Alpha-2_Code", std::string(k.work_country.code()));
    xml::Element& status = employment.add("wd:Worker_Status_Data");
    status.add("wd:Active", k.status == EmploymentStatus::terminated ? "0" : "1");
    status.add("wd:Hire_Date", k.hire_date.iso());
    status.add("wd:Terminated", k.status == EmploymentStatus::terminated ? "1" : "0");
    if (k.termination_date) {
        status.add("wd:Termination_Date", k.termination_date->iso());
    }
    status.add("wd:On_Leave", k.status == EmploymentStatus::on_leave ? "1" : "0");

    if (!k.cost_center.empty()) {
        xml::Element& org = data.add("wd:Organization_Data").add("wd:Worker_Organization_Data").add("wd:Organization_Data");
        org.add("wd:Organization_Code", k.cost_center);
        id_element(org.add("wd:Organization_Type_Reference"), "Organization_Type_ID", "COST_CENTER");
    }
    out.value = xml::write(envelope);
    return out;
}

}  // namespace blackbox::adapters::workday
