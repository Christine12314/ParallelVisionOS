#pragma once

#include "parallelvision/sessions.hpp"

namespace httplib {
class Server;
struct Request;
struct Response;
}

namespace pv {

void register_login(httplib::Server& server, Sessions& sessions);
std::optional<Identity> authenticate_request(Sessions& sessions,
                                             const httplib::Request& request,
                                             httplib::Response& response);

} // namespace pv
