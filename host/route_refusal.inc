std::string Core::route_refusal(const std::string& service, const std::string& to, const std::string& channel) {
    const Route rt = route_for(service, to, channel);
    return rt.ok ? std::string() : rt.refusal;
}
