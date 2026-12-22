# FlashKV

FlashKV is a small database that stores values under names called keys. It keeps them in memory for quick access and can log changes to disk so they survive a restart.

## Try a simple example

Think of a counter and a temporary access code. The demo increases the counter from 5 to 7, lets a second key expire, then kills and restarts the server.

**[Open the source code and step-by-step demo](https://github.com/devpatel122003/flashkv/tree/implementation#run-the-demo)**

The project files live on the `implementation` branch. To download them with Git, run

```bash
git clone --branch implementation https://github.com/devpatel122003/flashkv.git
cd flashkv
```
