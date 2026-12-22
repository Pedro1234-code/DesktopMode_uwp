## Habilitar loopback 🇧🇷

Para usar o App Installer, o cliente da Microsoft Store direto do Desktop Mode, os PWA standalone do Strawfox e o Megler, você tem que habilitar o acesso do app ao Xbox Device Portal no localhost.

Pra facilitar, eu fiz um pequeno app pra Android que só pede o IP do Xbox e a senha e configura tudo: 

[Xbox SSH Companion](https://drive.google.com/file/d/1fgCRY0FkfAlMuFoWGI1a8c1TzdIya4a9/view?usp=sharing)

Só precisa fazer isso denovo caso o console seja reiniciado.

----------------------------------------------------------------------------

## Enable loopback (Method 1, EN)

To use standalone Strawfox PWAs, Microsoft Store client, Appx Installer and Megler, you must enable these apps to reach Xbox Device Portal using another device.

To simplify this process, I made this simple Android app called Xbox SSH Companion: [Xbox SSH Companion](https://drive.google.com/file/d/1fgCRY0FkfAlMuFoWGI1a8c1TzdIya4a9/view?usp=sharing)

It allows to easily connect your phone to the Xbox and enable what the apps need.

## Enable Loopback (EN, Method 2)
In order to be able to use Xbox Device Portal directly from Strawfox, and use the Appx Installer feature, you must enable loopback every reboot. Here's how to do it:

- Start an SSH connection using whatever client on your phone or PC (needs to be on the same network as the Xbox)
- User: DevToolsUser
- Password: the Visual Studio PIN showed on Dev Home

Once connected to the shell, run: 

`CheckNetIsolation.exe LoopbackExempt -a -n="Microsoft.MicrosoftEdge.CoreShell_8wekyb3d8bbwe"` 

and

`CheckNetIsolation.exe LoopbackExempt -a -n="Microsoft.MicrosoftEdge.Gecko_8wekyb3d8bbwe"` 

and

`CheckNetIsolation.exe LoopbackExempt -a -n="Microsoft.MicrosoftEdge.Megler_8wekyb3d8bbwe"` 


You must do it every time the console reboots.

------------------------------

You can find SSH companion source in my profile.
