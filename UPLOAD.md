# Uploading to GitHub

The `~/Desktop/github` folder contains a clean, upload-ready copy (no build directories, no personal data, no `.git` history). All documentation is in English; firmware sources are unchanged.

## 1. Review the contents

```bash
cd ~/Desktop/github
find . -maxdepth 3 -type f | sort
```

## 2. Configure your Git identity (once)

```bash
git config --global user.name "Your Name"
git config --global user.email "you@example.com"
```

## 3. Create the commit

```bash
cd ~/Desktop/github
git init -b main
git add .
git commit -m "Initial commit: PM-AG-8M6 ESP32-C3 controllers and manuals"
```

## 4. Create an empty repository on GitHub

Go to https://github.com/new, enter a repository name (e.g. `heater-pm-ag-8m6`), leave **"Add a README file"** and license unchecked (both are already included), and create the repository.

## 5. Add the remote and push

```bash
git remote add origin https://github.com/<your-account>/<repository-name>.git
git push -u origin main
```

For SSH use `git@github.com:<your-account>/<repository-name>.git` instead.

## Notes

- No passwords, WiFi credentials, MQTT accounts or phone numbers are stored in the repository. Network and SMS settings are entered in the web interface and saved in the ESP32-C3 NVS. The default web password `12345678` is a public factory default – change it after your first login.
- `LICENSE` is MIT by default; edit it before committing if you prefer another license.
- You can verify both builds before pushing:
  ```bash
  cd heater-PM-AG-8M6-mqtt && pio run -e esp32c3
  cd ../heater-PM-AG-8M6-mqtt-gsm && pio run -e esp32c3
  ```
  Remove any generated `.pio/` directories afterwards (they are ignored by `.gitignore`).
