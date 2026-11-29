CpapDash for Linux x86_64 (Debian 13 trixie)

Built the way the Docker image is built (Debian trixie, the same patched
Drogon), and linked against trixie's libraries, so it runs on Debian 13 or a
system with the same library versions. Everything else runs the Docker image.

What is in it:

    hms_cpap              the service
    static/browser/       the web UI, found beside the binary
    models/               the narrator model, found beside the binary
    hms-cpap.service      a sample systemd unit for /opt/hms-cpap
    runtime-packages.txt  the Debian packages it needs (the Docker image's list)

Install, as the user the service will run as:

    sudo apt-get install --no-install-recommends $(cat hms-cpap/runtime-packages.txt)
    sudo rm -rf /opt/hms-cpap
    sudo tar -xzf hms-cpap-linux-x86_64.tar.gz -C /opt
    sed -e "s|__USER__|$USER|g" -e "s|__HOME__|$HOME|g" /opt/hms-cpap/hms-cpap.service \
        | sudo tee /etc/systemd/system/hms-cpap.service >/dev/null
    sudo systemctl daemon-reload
    sudo systemctl enable --now hms-cpap

Then open http://<this computer>:8893 to finish setup. The same lines install a
newer version. The config, the database and the card archive live in
~/.hms-cpap and are never touched.

Updates are not applied from the web UI on this build: install a newer
tarball the same way.

A computer that once built hms-cpap by hand may have its own Paho MQTT in
/usr/local/lib. That copy is found before Debian's, and the service stops at
start with "undefined symbol" and an mqtt name. Remove the hand-built
libpaho-mqtt* files from /usr/local/lib (then sudo ldconfig), or add
Environment=LD_LIBRARY_PATH=/usr/lib/x86_64-linux-gnu to the unit.
