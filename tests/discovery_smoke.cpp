#include "LanDiscovery.h"

#include <cassert>
#include <iostream>

int main() {
    LanBrowser browser;
    browser.processRecord(R"(=;lan0;IPv4;Studio\032Notes;_opennote._tcp;local;studio.local;192.0.2.10;5432;"protocol=1" "transport=tcp")");
    browser.processRecord(R"(=;lan1;IPv4;Studio\032Notes;_opennote._tcp;local;studio.local;192.0.2.11;5432;"transport=tcp" "protocol=1")");
    browser.processRecord(R"(=;lan1;IPv4;Team\032Notes;_opennote._tcp;local;team.local;192.0.2.12;8443;"protocol=1" "transport=tls" "tls-host=notes.example.test")");
    browser.processRecord(R"(=;lan1;IPv4;Future;_opennote._tcp;local;future.local;192.0.2.13;9999;"protocol=2" "transport=tcp")");
    browser.processRecord(R"(=;lan1;IPv4;Other;_other._tcp;local;other.local;192.0.2.14;9999;"protocol=1" "transport=tcp")");
    browser.processRecord(R"(=;lan1;IPv4;Wrong\032interface;_opennote._tcp;local;wrong.local;192.0.2.15;8443;"protocol=1" "transport=tcp" "bind=192.0.2.16")");

    auto results = browser.servers();
    assert(results.size() == 2);
    assert(results[0].name == "Studio Notes");
    assert((results[0].endpoint == ServerEndpoint{"192.0.2.10", 5432, false}));
    assert(results[1].name == "Team Notes");
    assert((results[1].endpoint == ServerEndpoint{"notes.example.test", 8443, true}));

    browser.processRecord(R"(-;lan0;IPv4;Studio\032Notes;_opennote._tcp;local)");
    results = browser.servers();
    assert(results.size() == 2 && results[0].endpoint.host == "192.0.2.11");
    browser.processRecord(R"(-;lan1;IPv4;Studio\032Notes;_opennote._tcp;local)");
    results = browser.servers();
    assert(results.size() == 1 && results[0].name == "Team Notes");
    std::cout << "PASS LAN service compatibility, duplicate records, secure profiles, and withdrawal\n";
}
