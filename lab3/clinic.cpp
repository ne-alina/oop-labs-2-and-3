#ifndef LAB_STAGE
#define LAB_STAGE 2
#endif

#if LAB_STAGE != 1 && LAB_STAGE != 2
#error LAB_STAGE must be 1 or 2
#endif

#ifndef BOOST_ALL_NO_LIB
#define BOOST_ALL_NO_LIB
#endif

#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0A00
#endif

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json/src.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <optional>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
namespace fs = std::filesystem;
using net::ip::tcp;
using Number = std::int64_t;

enum class ErrorKind { invalid, missing, conflict };

struct DomainError : std::runtime_error {
    ErrorKind kind;
    DomainError(ErrorKind kind, const char* message) : std::runtime_error(message), kind(kind) {}
};

template<class Entity>
const Entity& require(const std::map<Number, Entity>& items, Number id, const char* message) {
    auto it = items.find(id);
    if (it == items.end()) throw DomainError(ErrorKind::missing, message);
    return it->second;
}

void requireText(const std::string& value, const char* message) {
    if (value.find_first_not_of(" \t\r\n\v\f") == std::string::npos)
        throw DomainError(ErrorKind::invalid, message);
}

struct Person { Number id; std::string name; };
struct Slot {
    Number id, doctorId;
    std::string start;
    std::vector<Number> waiting;
    std::optional<Number> offered;
};
struct Appointment { Number id, slotId, patientId; bool cancelled; };
struct State {
    Number nextId = 1;
    std::map<Number, Person> patients, doctors;
    std::map<Number, Slot> slots;
    std::map<Number, Appointment> appointments;
};

enum class Role { patient, doctor };
template<class Data>
auto& people(Data& data, Role role) {
    return role == Role::patient ? data.patients : data.doctors;
}

bool validStart(std::string_view text) {
    if (text.size() != 16 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':')
        return false;
    const auto number = [text](std::size_t offset, std::size_t size) {
        int value = 0;
        for (char c : text.substr(offset, size)) {
            if (c < '0' || c > '9') return -1;
            value = value * 10 + c - '0';
        }
        return value;
    };
    const int year = number(0, 4), month = number(5, 2), day = number(8, 2);
    const int hour = number(11, 2), minute = number(14, 2);
    if (year < 1 || month < 1 || day < 1 || hour < 0 || hour > 23 || (minute != 0 && minute != 30))
        return false;
    using namespace std::chrono;
    return year_month_day{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)},
                          std::chrono::day{static_cast<unsigned>(day)}}.ok();
}

bool booked(const State& state, Number slotId) {
    return std::any_of(state.appointments.begin(), state.appointments.end(), [slotId](const auto& entry) {
        return entry.second.slotId == slotId && !entry.second.cancelled;
    });
}

// GoF Observer: the publisher reports that a slot became free.
// The subscriber decides how the waitlist reacts in the same transaction.
class SlotObserver {
public:
    virtual ~SlotObserver() = default;
    virtual void freed(Slot& slot) const = 0;
};

class WaitlistObserver final : public SlotObserver {
public:
    void freed(Slot& slot) const override {
        if (slot.offered || slot.waiting.empty()) return;
        slot.offered = slot.waiting.front();
        slot.waiting.erase(slot.waiting.begin());
    }
};

class Storage {
public:
    virtual ~Storage() = default;
    virtual State load() const = 0;
    virtual void save(const State& state) = 0;
};

class Clinic {
    Storage& storage_;
    State data_;
    std::vector<const SlotObserver*> observers_;

    template<class Change>
    auto change(Change operation) {
        State next = data_;
        auto result = operation(next);
        storage_.save(next);
        data_ = std::move(next);
        return result;
    }

    static Number allocate(State& state) {
        if (state.nextId == std::numeric_limits<Number>::max())
            throw std::runtime_error("ID space exhausted");
        return state.nextId++;
    }

    void notifyFreed(Slot& slot) const {
        for (const auto* observer : observers_) observer->freed(slot);
    }

public:
    explicit Clinic(Storage& storage) : storage_(storage), data_(storage.load()) {}
    void subscribe(const SlotObserver& observer) { observers_.push_back(&observer); }
    const State& read() const { return data_; }

    Person savePerson(Role role, std::optional<Number> id, std::string name) {
        requireText(name, "Name must not be blank");
        if (id) require(people(data_, role), *id, "Person not found");
        return change([&](State& state) {
            Person person{id ? *id : allocate(state), std::move(name)};
            people(state, role).insert_or_assign(person.id, person);
            return person;
        });
    }

    void removePerson(Role role, Number id) {
        require(people(data_, role), id, "Person not found");
        for (const auto& [key, slot] : data_.slots) {
            const bool referenced = role == Role::doctor ? slot.doctorId == id :
                slot.offered == id || std::find(slot.waiting.begin(), slot.waiting.end(), id) != slot.waiting.end();
            if (referenced) throw DomainError(ErrorKind::conflict, "Person is referenced by the schedule or waitlist");
        }
        if (role == Role::patient) {
            for (const auto& [key, appointment] : data_.appointments)
                if (appointment.patientId == id)
                    throw DomainError(ErrorKind::conflict, "Patient has appointment history");
        }
        change([&](State& state) { return people(state, role).erase(id); });
    }

    Slot saveSlot(std::optional<Number> id, Number doctor, std::string start) {
        require(data_.doctors, doctor, "Doctor not found");
        if (!validStart(start))
            throw DomainError(ErrorKind::invalid, "Use YYYY-MM-DDTHH:MM with minutes 00 or 30");
        if (id) {
            const auto& current = require(data_.slots, *id, "Slot not found");
            if (current.doctorId == doctor && current.start == start) return current;
            checkUnused(current);
        }
        for (const auto& [key, slot] : data_.slots) {
            if (slot.doctorId == doctor && slot.start == start && id != key)
                throw DomainError(ErrorKind::conflict, "Doctor already has a slot at this time");
        }
        return change([&](State& state) {
            Slot slot{id ? *id : allocate(state), doctor, std::move(start), {}, {}};
            state.slots.insert_or_assign(slot.id, slot);
            return slot;
        });
    }

    void checkUnused(const Slot& slot) const {
        if (slot.offered || !slot.waiting.empty())
            throw DomainError(ErrorKind::conflict, "Slot has a waitlist");
        for (const auto& [id, appointment] : data_.appointments)
            if (appointment.slotId == slot.id)
                throw DomainError(ErrorKind::conflict, "Slot has appointment history");
    }

    void removeSlot(Number id) {
        checkUnused(require(data_.slots, id, "Slot not found"));
        change([&](State& state) { return state.slots.erase(id); });
    }

    Appointment book(Number slotId, Number patientId) {
        const auto& slot = require(data_.slots, slotId, "Slot not found");
        require(data_.patients, patientId, "Patient not found");
        if (booked(data_, slotId) || (slot.offered && slot.offered != patientId))
            throw DomainError(ErrorKind::conflict, "Slot is booked or offered to another patient");
        for (const auto& [id, appointment] : data_.appointments) {
            if (!appointment.cancelled && appointment.patientId == patientId &&
                data_.slots.at(appointment.slotId).start == slot.start)
                throw DomainError(ErrorKind::conflict, "Patient has an appointment at this time");
        }
        return change([&](State& state) {
            state.slots.at(slotId).offered.reset();
            Appointment appointment{allocate(state), slotId, patientId, false};
            state.appointments.emplace(appointment.id, appointment);
            return appointment;
        });
    }

    Appointment cancel(Number id) {
        const auto& appointment = require(data_.appointments, id, "Appointment not found");
        if (appointment.cancelled)
            throw DomainError(ErrorKind::conflict, "Appointment is already cancelled");
        return change([&](State& state) {
            auto& current = state.appointments.at(id);
            current.cancelled = true;
            notifyFreed(state.slots.at(current.slotId));
            return current;
        });
    }

#if LAB_STAGE == 2
    void join(Number slotId, Number patientId) {
        const auto& slot = require(data_.slots, slotId, "Slot not found");
        require(data_.patients, patientId, "Patient not found");
        if (!booked(data_, slotId) && !slot.offered)
            throw DomainError(ErrorKind::conflict, "Slot is free; book it directly");
        if (slot.offered == patientId || std::find(slot.waiting.begin(), slot.waiting.end(), patientId) != slot.waiting.end())
            throw DomainError(ErrorKind::conflict, "Patient is already on the waitlist");
        for (const auto& [id, appointment] : data_.appointments)
            if (!appointment.cancelled && appointment.slotId == slotId && appointment.patientId == patientId)
                throw DomainError(ErrorKind::conflict, "Patient already booked this slot");
        change([&](State& state) { state.slots.at(slotId).waiting.push_back(patientId); return true; });
    }

    void leave(Number slotId, Number patientId) {
        const auto& slot = require(data_.slots, slotId, "Slot not found");
        if (slot.offered != patientId && std::find(slot.waiting.begin(), slot.waiting.end(), patientId) == slot.waiting.end())
            throw DomainError(ErrorKind::missing, "Patient not on waitlist");
        change([&](State& state) {
            auto& current = state.slots.at(slotId);
            if (current.offered == patientId) {
                current.offered.reset();
                notifyFreed(current);
            } else {
                current.waiting.erase(std::find(current.waiting.begin(), current.waiting.end(), patientId));
            }
            return true;
        });
    }
#endif
};

json::object toJson(const Person& person) { return {{"id", person.id}, {"name", person.name}}; }

json::object toJson(const Slot& slot) {
    return {{"id", slot.id}, {"doctor_id", slot.doctorId}, {"start", slot.start}, {"duration_minutes", 30}};
}

json::object toJson(const Appointment& appointment) {
    return {{"id", appointment.id}, {"slot_id", appointment.slotId}, {"patient_id", appointment.patientId},
            {"status", appointment.cancelled ? "cancelled" : "booked"}};
}

template<class Map>
json::array toJsonList(const Map& items) {
    json::array result;
    for (const auto& [id, item] : items) result.emplace_back(toJson(item));
    return result;
}

json::object waitlist(const Slot& slot) {
    json::array waiting;
    for (Number id : slot.waiting) waiting.emplace_back(id);
    return {{"slot_id", slot.id}, {"waiting", std::move(waiting)},
            {"offered_to", slot.offered ? json::value(*slot.offered) : json::value(nullptr)}};
}

class JsonFile final : public Storage {
    fs::path path_;

public:
    explicit JsonFile(fs::path path) : path_(std::move(path)) {}

    State load() const override {
        if (!fs::exists(path_)) return {};
        std::ifstream input(path_, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot open storage file");
        const std::string bytes((std::istreambuf_iterator<char>(input)), {});
        const auto document = json::parse(bytes);
        const auto& root = document.as_object();
        State state;
        state.nextId = root.at("next_id").as_int64();
        const auto loadPeople = [&](const char* name, auto& target) {
            for (const auto& value : root.at(name).as_array()) {
                const auto& item = value.as_object();
                const auto id = item.at("id").as_int64();
                target.emplace(id, Person{id, std::string(item.at("name").as_string())});
            }
        };
        loadPeople("patients", state.patients);
        loadPeople("doctors", state.doctors);
        for (const auto& value : root.at("slots").as_array()) {
            const auto& item = value.as_object();
            const auto id = item.at("id").as_int64();
            Slot slot{id, item.at("doctor_id").as_int64(), std::string(item.at("start").as_string()), {}, {}};
            if (const auto* waiting = item.if_contains("waiting"))
                for (const auto& patient : waiting->as_array()) slot.waiting.push_back(patient.as_int64());
            if (const auto* offered = item.if_contains("offered_to"); offered && !offered->is_null())
                slot.offered = offered->as_int64();
#if LAB_STAGE == 1
            if (slot.offered || !slot.waiting.empty())
                throw std::runtime_error("Use iteration 2 to open a file with waitlist data");
#endif
            state.slots.emplace(id, std::move(slot));
        }
        for (const auto& value : root.at("appointments").as_array()) {
            const auto& item = value.as_object();
            const auto id = item.at("id").as_int64();
            const auto& status = item.at("status").as_string();
            if (status != "booked" && status != "cancelled") throw std::runtime_error("Unknown appointment status");
            state.appointments.emplace(id, Appointment{id, item.at("slot_id").as_int64(),
                                                       item.at("patient_id").as_int64(), status == "cancelled"});
        }
        return state;
    }

    void save(const State& state) override {
        json::array slots;
        for (const auto& [id, slot] : state.slots) {
            auto item = toJson(slot);
#if LAB_STAGE == 2
            auto queue = waitlist(slot);
            item["waiting"] = std::move(queue.at("waiting"));
            item["offered_to"] = std::move(queue.at("offered_to"));
#endif
            slots.emplace_back(std::move(item));
        }
        const json::object root{{"next_id", state.nextId}, {"patients", toJsonList(state.patients)},
                                {"doctors", toJsonList(state.doctors)}, {"slots", std::move(slots)},
                                {"appointments", toJsonList(state.appointments)}};
        auto temporary = path_;
        temporary += ".tmp";
        try {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output.exceptions(std::ios::badbit | std::ios::failbit);
            output << json::serialize(root) << '\n';
            output.close();
            fs::rename(temporary, path_);
        } catch (...) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
            throw;
        }
    }
};

// HTTP-адаптер.
using Request = http::request<http::string_body>;
using Response = http::response<http::string_body>;

struct ApiError : std::runtime_error {
    http::status status;
    std::string allow;
    ApiError(http::status status, const char* message, std::string allow = {})
        : std::runtime_error(message), status(status), allow(std::move(allow)) {}
};

Response response(unsigned version, http::status status, json::value body = nullptr) {
    Response result{status, version};
    result.keep_alive(false);
    if (status != http::status::no_content) {
        result.set(http::field::content_type, "application/json; charset=utf-8");
        result.body() = json::serialize(body);
        result.prepare_payload();
    }
    return result;
}

json::object readBody(const Request& request, std::initializer_list<std::string_view> fields,
                      bool allowEmpty = false) {
    if (allowEmpty && request.body().empty()) return {};
    boost::system::error_code ec;
    auto body = json::parse(request.body(), ec);
    if (ec || !body.is_object()) throw DomainError(ErrorKind::invalid, "Expected a JSON object");
    auto& object = body.as_object();
    for (const auto& field : object) {
        const std::string_view key(field.key().data(), field.key().size());
        if (std::find(fields.begin(), fields.end(), key) == fields.end())
            throw DomainError(ErrorKind::invalid, "Unexpected JSON field");
    }
    return std::move(object);
}

std::string readText(const json::object& object, const char* key) {
    const auto* value = object.if_contains(key);
    if (!value || !value->is_string()) throw DomainError(ErrorKind::invalid, "Missing or invalid string field");
    return std::string(value->as_string());
}

Number readNumber(const json::object& object, const char* key, Number minimum) {
    const auto* value = object.if_contains(key);
    if (!value || !value->is_int64() || value->as_int64() < minimum)
        throw DomainError(ErrorKind::invalid, "Missing or invalid integer field");
    return value->as_int64();
}

Number parsePositive(std::string_view text, const char* message) {
    Number value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value <= 0)
        throw DomainError(ErrorKind::invalid, message);
    return value;
}

std::vector<std::string_view> routeParts(const Request& request) {
    auto path = std::string_view(request.target().data(), request.target().size());
    path = path.substr(0, path.find('?'));
    std::vector<std::string_view> parts;
    if (path.empty() || path.front() != '/') return parts;
    path.remove_prefix(1);
    for (;;) {
        const auto slash = path.find('/');
        parts.push_back(path.substr(0, slash));
        if (slash == std::string_view::npos) return parts;
        path.remove_prefix(slash + 1);
    }
}

[[noreturn]] void wrongMethod(const char* allow) {
    throw ApiError(http::status::method_not_allowed, "Method not allowed", allow);
}

class Api {
    Clinic& clinic_;
    using Verb = http::verb;
    using Status = http::status;
    using Parts = std::vector<std::string_view>;

    Response persons(const Request& req, const Parts& path, Role role) {
        const auto method = req.method();
        const auto v = req.version();
        const auto& items = people(clinic_.read(), role);
        if (path.size() == 1) {
            if (method == Verb::get) return response(v, Status::ok, toJsonList(items));
            if (method == Verb::post) {
                auto body = readBody(req, {"name"});
                return response(v, Status::created, toJson(clinic_.savePerson(role, {}, readText(body, "name"))));
            }
            wrongMethod("GET, POST");
        }
        const auto id = parsePositive(path[1], "Invalid person ID");
        if (method == Verb::get) return response(v, Status::ok, toJson(require(items, id, "Person not found")));
        if (method == Verb::put) {
            auto body = readBody(req, {"name"});
            return response(v, Status::ok, toJson(clinic_.savePerson(role, id, readText(body, "name"))));
        }
        if (method == Verb::delete_) {
            clinic_.removePerson(role, id);
            return response(v, Status::no_content);
        }
        wrongMethod("GET, PUT, DELETE");
    }

    Response listSlots(const Request& req, std::optional<Number> doctor, bool freeOnly) {
        const auto& state = clinic_.read();
        if (doctor) require(state.doctors, *doctor, "Doctor not found");
        json::array items;
        for (const auto& [id, slot] : state.slots) {
            if (doctor && slot.doctorId != doctor) continue;
            const bool available = !slot.offered && !booked(state, id);
            if (freeOnly && !available) continue;
            auto item = toJson(slot);
            item["available"] = available;
            items.emplace_back(std::move(item));
        }
        return response(req.version(), Status::ok, std::move(items));
    }

    Response slots(const Request& req, const Parts& path) {
        const auto method = req.method();
        const auto v = req.version();
        const auto& state = clinic_.read();
        if (path.size() == 1) {
            if (method == Verb::get) return listSlots(req, {}, false);
            if (method == Verb::post) {
                auto body = readBody(req, {"doctor_id", "start"});
                auto slot = clinic_.saveSlot({}, readNumber(body, "doctor_id", 1), readText(body, "start"));
                return response(v, Status::created, toJson(slot));
            }
            wrongMethod("GET, POST");
        }
        const auto id = parsePositive(path[1], "Invalid slot ID");
#if LAB_STAGE == 2
        if (path.size() >= 3) {
            if (path.size() == 4) {
                if (method != Verb::delete_) wrongMethod("DELETE");
                clinic_.leave(id, parsePositive(path[3], "Invalid patient ID"));
                return response(v, Status::no_content);
            }
            if (method == Verb::get)
                return response(v, Status::ok, waitlist(require(state.slots, id, "Slot not found")));
            if (method == Verb::post) {
                auto body = readBody(req, {"patient_id"});
                clinic_.join(id, readNumber(body, "patient_id", 1));
                return response(v, Status::created, waitlist(state.slots.at(id)));
            }
            wrongMethod("GET, POST");
        }
#endif
        if (method == Verb::get) {
            const auto& slot = require(state.slots, id, "Slot not found");
            auto item = toJson(slot);
            item["available"] = !slot.offered && !booked(state, id);
            return response(v, Status::ok, std::move(item));
        }
        if (method == Verb::put) {
            auto body = readBody(req, {"doctor_id", "start"});
            return response(v, Status::ok, toJson(clinic_.saveSlot(id, readNumber(body, "doctor_id", 1), readText(body, "start"))));
        }
        if (method == Verb::delete_) {
            clinic_.removeSlot(id);
            return response(v, Status::no_content);
        }
        wrongMethod("GET, PUT, DELETE");
    }

    Response appointments(const Request& req, const Parts& path) {
        const auto method = req.method();
        const auto v = req.version();
        const auto& items = clinic_.read().appointments;
        if (path.size() == 1) {
            if (method == Verb::get) return response(v, Status::ok, toJsonList(items));
            if (method == Verb::post) {
                auto body = readBody(req, {"slot_id", "patient_id"});
                return response(v, Status::created,
                                toJson(clinic_.book(readNumber(body, "slot_id", 1), readNumber(body, "patient_id", 1))));
            }
            wrongMethod("GET, POST");
        }
        const auto id = parsePositive(path[1], "Invalid appointment ID");
        if (path.size() == 2) {
            if (method != Verb::get) wrongMethod("GET");
            return response(v, Status::ok, toJson(require(items, id, "Appointment not found")));
        }
        if (method != Verb::post) wrongMethod("POST");
        readBody(req, {}, true);
        return response(v, Status::ok, toJson(clinic_.cancel(id)));
    }

public:
    explicit Api(Clinic& clinic) : clinic_(clinic) {}
    Response handle(const Request& req) {
        try {
            const auto path = routeParts(req);
            const auto v = req.version();
            if (path.size() == 1 && path[0].empty()) {
                if (req.method() != Verb::get) wrongMethod("GET");
                return response(v, Status::ok, json::object{{"service", "Clinic appointments"},
                    {"iteration", LAB_STAGE}, {"resources", json::array{"/patients", "/doctors", "/slots", "/appointments"}}});
            }
            if (!path.empty()) {
                if (path[0] == "patients" && path.size() <= 2) return persons(req, path, Role::patient);
                if (path[0] == "doctors" && path.size() <= 2) return persons(req, path, Role::doctor);
                if (path[0] == "doctors" && path.size() == 3 && path[2] == "available-slots") {
                    if (req.method() != Verb::get) wrongMethod("GET");
                    return listSlots(req, parsePositive(path[1], "Invalid doctor ID"), true);
                }
                if (path[0] == "slots" && path.size() <= 2) return slots(req, path);
#if LAB_STAGE == 2
                if (path[0] == "slots" && (path.size() == 3 || path.size() == 4) && path[2] == "waitlist")
                    return slots(req, path);
#endif
                if (path[0] == "appointments" && (path.size() <= 2 || (path.size() == 3 && path[2] == "cancel")))
                    return appointments(req, path);
            }
            throw ApiError(Status::not_found, "Route not found");
        } catch (const DomainError& e) {
            auto status = Status::bad_request;
            if (e.kind == ErrorKind::missing) status = Status::not_found;
            if (e.kind == ErrorKind::conflict) status = Status::conflict;
            return response(req.version(), status, json::object{{"error", e.what()}});
        } catch (const ApiError& e) {
            auto result = response(req.version(), e.status, json::object{{"error", e.what()}});
            if (!e.allow.empty()) result.set(http::field::allow, e.allow);
            return result;
        } catch (const std::exception& e) {
            std::cerr << "Request failed: " << e.what() << '\n';
            return response(req.version(), Status::internal_server_error, json::object{{"error", "Internal server error"}});
        }
    }
};

void serve(Api& api, unsigned short port) {
    net::io_context context;
    const auto address = net::ip::make_address_v4("127.0.0.1");
    tcp::acceptor acceptor(context, {address, port});
    std::cout << "Listening on http://127.0.0.1:" << port << std::endl;
    for (;;) {
        tcp::socket socket(context);
        acceptor.accept(socket);
        beast::flat_buffer buffer;
        http::request_parser<http::string_body> parser;
        parser.body_limit(64 * 1024);
        boost::system::error_code ec;
        http::read(socket, buffer, parser, ec);
        if (!ec) {
            auto result = api.handle(parser.get());
            http::write(socket, result, ec);
        } else if (ec.category() == make_error_code(http::error::bad_method).category() &&
                   ec != http::error::end_of_stream) {
            const auto status = ec == http::error::body_limit ? http::status::payload_too_large : http::status::bad_request;
            auto result = response(11, status, json::object{{"error", ec.message()}});
            http::write(socket, result, ec);
        }
        socket.shutdown(tcp::socket::shutdown_send, ec);
    }
}

class MemoryStorage final : public Storage {
public:
    State data;
    State load() const override { return data; }
    void save(const State& state) override { data = state; }
};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class Action>
void expect(ErrorKind kind, Action operation) {
    try { operation(); }
    catch (const DomainError& e) {
        check(kind == e.kind, "Unexpected domain error");
        return;
    }
    throw std::runtime_error("Expected domain error");
}

struct TestClinic {
    MemoryStorage storage;
    WaitlistObserver observer;
    Clinic clinic{storage};
    Number doctor = clinic.savePerson(Role::doctor, {}, "Dr Demo").id;
    Number patient = clinic.savePerson(Role::patient, {}, "Anna").id;
    Number other = clinic.savePerson(Role::patient, {}, "Max").id;
    Number slot = clinic.saveSlot({}, doctor, "2030-01-15T10:30").id;
    TestClinic() {
#if LAB_STAGE == 2
        clinic.subscribe(observer);
#endif
    }
};

void testSchedule() {
    TestClinic t;
    expect(ErrorKind::invalid, [&] { t.clinic.saveSlot({}, t.doctor, "2030-02-29T10:30"); });
    expect(ErrorKind::invalid, [&] { t.clinic.saveSlot({}, t.doctor, "2030-01-15T10:15"); });
    expect(ErrorKind::conflict, [&] { t.clinic.saveSlot({}, t.doctor, "2030-01-15T10:30"); });
    expect(ErrorKind::conflict, [&] { t.clinic.removePerson(Role::doctor, t.doctor); });
}

void testBooking() {
    TestClinic t;
    expect(ErrorKind::missing, [&] { t.clinic.book(t.slot, 999); });
    auto visit = t.clinic.book(t.slot, t.patient);
    expect(ErrorKind::conflict, [&] { t.clinic.book(t.slot, t.other); });
    expect(ErrorKind::conflict, [&] { t.clinic.removeSlot(t.slot); });
    check(t.clinic.read().appointments.size() == 1, "Rejected booking changed history");
    const auto anotherDoctor = t.clinic.savePerson(Role::doctor, {}, "Dr Other").id;
    const auto simultaneous = t.clinic.saveSlot({}, anotherDoctor, "2030-01-15T10:30").id;
    expect(ErrorKind::conflict, [&] { t.clinic.book(simultaneous, t.patient); });
    check(!visit.cancelled, "New visit must be active");
}

void testCancellation() {
    TestClinic t;
    auto visit = t.clinic.book(t.slot, t.patient);
    check(t.clinic.cancel(visit.id).cancelled, "Cancellation was not recorded");
    expect(ErrorKind::conflict, [&] { t.clinic.cancel(visit.id); });
    auto next = t.clinic.book(t.slot, t.other);
    check(next.id != visit.id && t.clinic.read().appointments.size() == 2, "Visit history was lost");
}

#if LAB_STAGE == 2
void testWaitlist() {
    TestClinic t;
    const auto third = t.clinic.savePerson(Role::patient, {}, "Nina").id;
    auto visit = t.clinic.book(t.slot, t.patient);
    t.clinic.join(t.slot, t.other);
    t.clinic.join(t.slot, third);
    expect(ErrorKind::conflict, [&] { t.clinic.join(t.slot, third); });
    t.clinic.cancel(visit.id);
    check(t.clinic.read().slots.at(t.slot).offered == t.other, "FIFO offer was not made");
    expect(ErrorKind::conflict, [&] { t.clinic.book(t.slot, third); });
    t.clinic.leave(t.slot, t.other);
    check(t.clinic.read().slots.at(t.slot).offered == third, "Declined offer was not passed to the next patient");
    check(t.clinic.book(t.slot, third).patientId == third, "Offered slot could not be booked");
    check(!t.clinic.read().slots.at(t.slot).offered, "Accepted offer was not cleared");
}
#endif

int main(int argc, char* argv[]) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--test") {
            testSchedule();
            testBooking();
            testCancellation();
#if LAB_STAGE == 2
            testWaitlist();
#endif
            std::cout << "All clinic tests passed (iteration " << LAB_STAGE << ")\n";
            return 0;
        }
        if (argc > 3) throw std::runtime_error("Usage: clinic [port [data.json]] or clinic --test");
        const auto port = argc > 1 ? parsePositive(argv[1], "Invalid port") : 8081;
        if (port > 65535) throw std::runtime_error("Invalid port");
        JsonFile storage(argc > 2 ? argv[2] : "clinic.json");
        WaitlistObserver waiting;
        Clinic clinic(storage);
#if LAB_STAGE == 2
        clinic.subscribe(waiting);
#endif
        Api api(clinic);
        serve(api, static_cast<unsigned short>(port));
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
