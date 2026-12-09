# 这是一个移植的DLSS5 插件，目前支持20/30/40/50系显卡

### 本次升级将 UE 5.8 版的渲染功能移植到 DLSS5Render，工程继续使用 UE 5.7。新版插件在 Win64 / DX12 下自行初始化 NVIDIA NGX，并直接调用 nvngx_dlssnr.dll，简化安装与部署。

### 在 Movie Render Queue（MRQ） 中，可通过 Additional DLSS5 Layers 叠加多层效果。每层可独立启停，并调整风格、强度、局部色调和结构。所有层都在 MRQ 完成采样合成后按顺序执行，每层保留独立的时序历史。留空附加层列表即可使用原有的单层流程。
## 使用请下载release里的zip文件，github不能提交超过100MB，因此不能提交到源码中。
## 下载
查看发布版本：[Releases](https://github.com/MonsterGuo/DLSS5RenderPass/releases)

### * 使用前请下载发布版本，目前支持5.6~5.8

## 0.这个工具只是一个粗略的版本，可以窥见DLSS5 的效果。  
<img width="1920" height="1080" alt="SQ_Scifi_Mechanic_Base 0000" src="https://github.com/user-attachments/assets/a1ec9433-302d-47d2-a3ea-b779d841a82a" />



  <img width="1920" height="1080" alt="SQ_Fishermans_Cabin 0410" src="https://github.com/user-attachments/assets/108cbceb-1a28-4356-a0d1-4e284390cf8f" />


  ## 1.启用插件
  <img width="1463" height="1088" alt="ScreenShot_2026-09-08_160431_954" src="https://github.com/user-attachments/assets/ff3bf2d5-fc3a-462e-9c60-6d7ef152faa4" />

  ## 2.渲染设置选项，然后渲染
  <img width="881" height="800" alt="setttings" src="https://github.com/user-attachments/assets/ebb946f6-4133-445b-ad5e-3f17497d5619" />


