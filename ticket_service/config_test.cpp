#include "config.h"
#include <cstdio>

int main() {
	int failures = 0;
	auto check = [&](bool ok, const char* text) {
		std::printf("%s: %s\n", ok ? "PASS" : "FAIL", text);
		if (!ok) ++failures;
	};
	std::string client;
	check(ticket_service::basic_auth_client_id(
		"Basic YWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWE6YmJiYmJiYmJiYmJiYmJiYmJiYmJiYmJiYmJiYmJiYmI=",
		client) && client == std::string(32, 'a'), "client id is extracted without exposing the secret");
	check(!ticket_service::basic_auth_client_id("Bearer token", client), "non-Basic credential is rejected");
	check(!ticket_service::basic_auth_client_id("Basic !!!", client), "malformed Base64 is rejected");
	check(!ticket_service::basic_auth_client_id("Basic YTpi", client), "unexpected client id length is rejected");
	return failures ? 1 : 0;
}
