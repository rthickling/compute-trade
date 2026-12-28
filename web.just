## @file
# @brief Imported recipes for the local web demo and a loopback-backed server deployment.
# @see docs/web.md for the page, ports and deployment limits.

# Build the release exchange and open the local web demo. Ctrl-C stops it.
web-demo port="8080":
    just demo-setup
    just build release
    python3 tools/web_runtime.py demo --port "{{ port }}"

# Keep the web page on loopback in the foreground for a service manager.
web-serve port="8082":
    just build release
    python3 tools/web_runtime.py serve --bind 127.0.0.1 --port "{{ port }}"

# Stop a web demo or deployment started from this checkout.
web-stop:
    python3 tools/web_runtime.py stop

# Build and start the exchange on loopback, with the web page on the chosen address.
# The host must already allow a packet socket, for example after setcap on ct_exchange.
web-deploy bind="0.0.0.0" port="8080":
    just build release
    python3 tools/web_runtime.py deploy --bind "{{ bind }}" --port "{{ port }}"
