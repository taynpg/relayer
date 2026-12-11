#include "client_id.h"

#include <QtCore/QRandomGenerator>
#include <QtCore/QStringList>

namespace relayer::core {

QString generateRandomClientId()
{
    // Same naming style as relayFile's Core/Utils/Common.cpp: a random
    // adjective plus a random noun, readable and easy to tell apart in the
    // peer list. No spaces so the id remains a single compact token.
    static const QStringList adjectives = {
        QStringLiteral("高兴的"), QStringLiteral("快乐的"), QStringLiteral("开心的"),
        QStringLiteral("兴奋的"), QStringLiteral("愉快的"), QStringLiteral("幸福的"),
        QStringLiteral("满足的"), QStringLiteral("喜悦的"), QStringLiteral("轻快的"),
        QStringLiteral("平静的"), QStringLiteral("安详的"), QStringLiteral("放松的"),
        QStringLiteral("淡定的"), QStringLiteral("从容的"), QStringLiteral("害羞的"),
        QStringLiteral("聪明的"), QStringLiteral("机智的"), QStringLiteral("伶俐的"),
        QStringLiteral("敏锐的"), QStringLiteral("灵活的"), QStringLiteral("勤劳的"),
        QStringLiteral("努力的"), QStringLiteral("勤奋的"), QStringLiteral("勇敢的"),
        QStringLiteral("坚强的"), QStringLiteral("果断的"), QStringLiteral("善良的"),
        QStringLiteral("温柔的"), QStringLiteral("体贴的"), QStringLiteral("可靠的"),
        QStringLiteral("诚实的"), QStringLiteral("神秘的"), QStringLiteral("优雅的"),
        QStringLiteral("可爱的"), QStringLiteral("呆萌的"), QStringLiteral("慢半拍的")
    };

    static const QStringList nouns = {
        QStringLiteral("小猫"), QStringLiteral("小狗"), QStringLiteral("小兔"),
        QStringLiteral("小熊"), QStringLiteral("小狐狸"), QStringLiteral("小狼"),
        QStringLiteral("小老虎"), QStringLiteral("小狮子"), QStringLiteral("小熊猫"),
        QStringLiteral("小企鹅"), QStringLiteral("小海豚"), QStringLiteral("小鲸鱼"),
        QStringLiteral("小螃蟹"), QStringLiteral("小刺猬"), QStringLiteral("小松鼠"),
        QStringLiteral("小仓鼠"), QStringLiteral("小浣熊"), QStringLiteral("小鹿"),
        QStringLiteral("小燕子"), QStringLiteral("小鹦鹉"), QStringLiteral("小鸽子"),
        QStringLiteral("小喜鹊"), QStringLiteral("小蝴蝶"), QStringLiteral("小蜜蜂"),
        QStringLiteral("小蜻蜓"), QStringLiteral("小瓢虫"), QStringLiteral("小蚂蚁"),
        QStringLiteral("老虎"), QStringLiteral("狮子"), QStringLiteral("猎豹"),
        QStringLiteral("灰狼"), QStringLiteral("北极熊"), QStringLiteral("老鹰"),
        QStringLiteral("大象"), QStringLiteral("长颈鹿"), QStringLiteral("骑士"),
        QStringLiteral("法师"), QStringLiteral("战士"), QStringLiteral("医生"),
        QStringLiteral("老师"), QStringLiteral("画家"), QStringLiteral("歌手"),
        QStringLiteral("旅人"), QStringLiteral("天使"), QStringLiteral("精灵"),
        QStringLiteral("凤凰"), QStringLiteral("麒麟"), QStringLiteral("星星"),
        QStringLiteral("月亮"), QStringLiteral("太阳"), QStringLiteral("云朵"),
        QStringLiteral("雪花"), QStringLiteral("彩虹"), QStringLiteral("石头"),
        QStringLiteral("木头"), QStringLiteral("火焰"), QStringLiteral("流水"),
        QStringLiteral("花朵"), QStringLiteral("小草"), QStringLiteral("树叶"),
        QStringLiteral("书本"), QStringLiteral("铅笔"), QStringLiteral("蜡烛"),
        QStringLiteral("灯笼"), QStringLiteral("镜子"), QStringLiteral("钟表"),
        QStringLiteral("钥匙"), QStringLiteral("宝箱"), QStringLiteral("皇冠")
    };

    auto* random = QRandomGenerator::global();
    return adjectives.at(static_cast<qsizetype>(random->bounded(adjectives.size())))
         + nouns.at(static_cast<qsizetype>(random->bounded(nouns.size())));
}

} // namespace relayer::core
