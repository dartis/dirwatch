# Linux (systemd)

System-wide service, starts at boot (see the comments in `inbox-service.service`):

```sh
sudo install -m 755 build/examples/inbox_service /usr/local/bin/
sudo mkdir -p /srv/inbox && sudo chown inbox:inbox /srv/inbox     # paths used in the unit
sudo cp inbox-service.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now inbox-service
```

Per-user alternative (no root; runs at boot only with lingering enabled):

```sh
mkdir -p ~/.config/systemd/user
sed -e '/^User=/d' -e '/^Group=/d' -e 's/multi-user.target/default.target/' \
    inbox-service.service > ~/.config/systemd/user/inbox-service.service
# edit the paths, then:
systemctl --user daemon-reload && systemctl --user enable --now inbox-service
sudo loginctl enable-linger "$USER"     # start at boot, not just at login
```

If you get `ResourceLimit` errors on very large trees: `sudo sysctl fs.inotify.max_user_watches=524288`
(persist it in `/etc/sysctl.d/`). The inbox service watches a single flat directory, so it needs one.
