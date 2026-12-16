# How to send a crash report

If Starfield crashes while Outpost Resource Map is installed, a free Microsoft tool called **WinDbg** can watch the game and write down exactly what went wrong. This takes about 10 minutes. You do not need to understand any of the text it shows. You only copy it and send it to me.

Nothing here changes your game or your save files.

## Step 1: Install WinDbg (once)

1. Open the **Microsoft Store** (press the Windows key, type `Store`, press Enter).
2. Search for **WinDbg**. Pick the one from **Microsoft Corporation** and click **Get** or **Install**.

(Prefer typing? Open **Windows Terminal** or **PowerShell** and run `winget install Microsoft.WinDbg`.)

## Step 2: Start the game, then attach WinDbg

1. Start Starfield and wait for the **main menu**. Do not load a save yet unless that is what crashes for you.
2. Open **WinDbg** from the Start menu.
3. Click **File**, then **Attach to process**.
4. In the list, find **Starfield.exe**, click it, and click **Attach**.
   - If you do not see it, close WinDbg, right-click WinDbg in the Start menu, choose **Run as administrator**, and try again.
5. The game will freeze for a moment. That is normal. At the bottom of the WinDbg window there is a box where you can type. Click in it, type these two lines, and press **Enter** after each:

   ```
   sxd av
   g
   ```

   The game now runs again. WinDbg stays open in the background. Leave it open.

## Step 3: Make the game crash

Do whatever makes it crash for you (for example, change a graphics setting in the menu, or open the Surface Map). Play normally until it happens.

When it crashes, the game window will freeze or disappear, and WinDbg will show a lot of text and stop. **That is what we want.** Do not close WinDbg yet.

If the game just closes and WinDbg shows nothing new, skip to **Step 5** and tell me that.

## Step 4: Save the report

Click in the same box at the bottom of WinDbg again and type these lines, one at a time, pressing **Enter** after each. Wait a few seconds for each to finish:

```
.logopen C:\Users\Public\starfield-crash.txt
kb 60
r
lm
.logclose
.dump /u /m C:\Users\Public\starfield-crash.dmp
q
```

The last line (`q`) closes the game and WinDbg. You are done with the debugger.

## Step 5: Send me the files

Please send me these files:

1. **`C:\Users\Public\starfield-crash.txt`** (the text report)
2. **The mod's log**: `OutpostResourceMap.log` in
   `Documents\My Games\Starfield\SFSE\Logs`
   (If you cannot find it, search your PC for `OutpostResourceMap.log`.)
3. A few lines in your message: what you were doing when it crashed, your graphics card (for example "AMD RX 7800 XT"), and the mod version.

The file `starfield-crash.dmp` (from the same `C:\Users\Public` folder) is bigger, around 60 MB. **Do not send it unless I ask for it.** It contains a snapshot of the game's memory.

Before you send the text report, you can open it in Notepad and check it. It lists the programs the game had loaded, so it may contain your Windows user name in file paths. If you do not want that shared, replace it with `USER` first.

## If something goes wrong

- **WinDbg shows an error when attaching:** run it as administrator (see Step 2).
- **The game never freezes and WinDbg shows nothing:** it did not crash that time. Try again, or just send me the mod log.
- **You typed a wrong line:** it does no harm. Type the next one.
- **The game is slow or choppy while WinDbg is attached:** that is normal. WinDbg is watching it. After you are done, close WinDbg and the game will go back to normal.

Thank you! Every report makes the mod more stable for everyone.
