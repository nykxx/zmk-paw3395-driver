# PAW3395 driver for Zephyr and ZMK

PixArt PAW3395の移動量をZephyr Inputの相対イベントとして送るモジュールです。Zephyr 4.1.0を使用するZMK mainで確認しています。ドライバーはZephyrのSPI、GPIO、Input APIを使います。

## westへの追加

使用するプロジェクトの `config/west.yml` の `remotes` と `projects` に、それぞれ次の項目を追加します。バージョンを固定する場合は `revision` にコミットSHAを指定します。

```yaml
manifest:
  remotes:
    - name: nykxx
      url-base: https://github.com/nykxx
  projects:
    - name: zmk-paw3395-driver
      remote: nykxx
      revision: main
      path: modules/paw3395
```

`west update zmk-paw3395-driver` で取り込みます。

## Devicetree

下はZMKで常時給電のセンサーを使用する例です。SPIコントローラー、pinctrlのSCK/MOSI/MISO、NCSとMOTIONのピン、MOTIONの極性は使用する基板に合わせて指定します。`CONFIG_GPIO=y` と、ZMKでは `CONFIG_ZMK_POINTING=y` を設定してください。Zephyrアプリから使う場合はZMKの入力リスナーを省略し、Zephyr Inputのコールバックで受け取れます。

```dts
&spi2 {
    status = "okay";

    paw3395: sensor@0 {
        compatible = "pixart,paw3395";
        reg = <0>;
        spi-max-frequency = <2000000>;
        cs-gpios = <&gpio0 19 GPIO_ACTIVE_LOW>;
        motion-gpios = <&gpio1 1 GPIO_ACTIVE_LOW>;
    };
};

/ {
    trackball_listener {
        compatible = "zmk,input-listener";
        device = <&paw3395>;
    };
};
```

- 1ファームウェアにつき1センサーです。SPI mode 3、4線式SPIとMOTIONを使用します。
- 読み取りアドレスとデータ転送をまたいでNCSを保持するため、センサー専用のSPIバスを使い、バス側の `cs-gpios` は省略します。
- 電源スイッチ付き基板ではセンサーノードに `power-gpios` と `off-gpios` を追加します。後者にはSCK、MOSI、MISOの順にGPIO指定を3つ記載します。SPIドライバーがデバイスPMのsuspendに対応している必要があります。 `CONFIG_PM_DEVICE=y` を指定し、SPIのsleep pinctrlは信号を駆動しないよう設定します。初期化失敗時はSPIと信号線を切り離せた場合に電源を停止します。

## CPIと移動イベント

`CONFIG_PAW3395_CPI` で初期感度を指定します。既定は800 CPIで、50〜26000の50刻みです。`<paw3395/paw3395.h>` の `paw3395_set_cpi()` は変更を受け付けると0を返し、モーションスレッドが両軸のレジスターへ反映します。範囲外や50の倍数以外は `-EINVAL` です。

リフトの判定を通ったバーストから、センサー座標の符号付き `INPUT_REL_X` と `INPUT_REL_Y` を順に報告します。Yイベントに同期フラグを付けます。方向補正、スクロール、キー操作、設定の保存は、利用側の入力処理で構成します。低電力モードは `CONFIG_PAW3395_LOW_POWER` で設定します。動作中のセンサー読み取り間隔は `CONFIG_PAW3395_REPORT_INTERVAL_MS`（既定8 ms）です。読み取った移動量を合算し、報告間隔を最低14 msにします。動きが止まったときも、残りの移動量を報告します。

## 出典と検証

PAW3395のレジスター初期化テーブル、SPIタイミング、動作モードはrktkの公開実装を参照しています。MITライセンスと著作権表示は `LICENSES/rktk-MIT.txt` に含めています。[rktkの参照コミット](https://github.com/nazo6/rktk/tree/421beb5eb06cd036fcfd18ac187595aec2f39ae5/crates/rktk-drivers-common/src/mouse/paw3395)

開発時に、相対X/Yの報告とリフト判定、模擬SPIによる初期化・CPI反映・電源停止をテストしています。実機ではボールの読み取りと配線を確認してください。
