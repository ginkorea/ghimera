#include "language.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <unordered_map>

#include "util.hpp"

namespace ghn {

namespace {

enum Script { Latin, Cyrillic, Arabic, Devanagari, Han, Kana, Hangul, Thai, Hebrew, Greek, Armenian, Georgian, Bengali, Gurmukhi, Gujarati, Tamil, Telugu, Other, Scripts };

Script script_of(uint32_t c) {
    struct Range { uint32_t first, last; Script script; };
    static constexpr Range ranges[] = {
        {'A', 'Z', Latin}, {'a', 'z', Latin}, {0xAA, 0xAA, Latin}, {0xBA, 0xBA, Latin}, {0xC0, 0xD6, Latin}, {0xD8, 0xF6, Latin}, {0xF8, 0x24F, Latin},
        {0x370, 0x3FF, Greek}, {0x400, 0x52F, Cyrillic}, {0x531, 0x587, Armenian}, {0x5D0, 0x5F2, Hebrew}, {0x620, 0x6D3, Arabic}, {0x6D5, 0x6FF, Arabic},
        {0x904, 0x939, Devanagari}, {0x93E, 0x94D, Devanagari}, {0x980, 0x9FF, Bengali}, {0xA00, 0xA7F, Gurmukhi}, {0xA80, 0xAFF, Gujarati},
        {0xB80, 0xBFF, Tamil}, {0xC00, 0xC7F, Telugu}, {0xE01, 0xE3A, Thai}, {0xE40, 0xE4E, Thai}, {0x10A0, 0x10FF, Georgian}, {0x1100, 0x11FF, Hangul},
        {0x1E00, 0x1EFF, Latin}, {0x1F00, 0x1FFF, Greek}, {0x3041, 0x3096, Kana}, {0x30A1, 0x30FA, Kana}, {0x30FC, 0x30FE, Kana}, {0x3130, 0x318F, Hangul},
        {0x3400, 0x4DBF, Han}, {0x4E00, 0x9FFF, Han}, {0xAC00, 0xD7A3, Hangul}, {0xF900, 0xFAFF, Han}, {0xFF21, 0xFF3A, Latin}, {0xFF41, 0xFF5A, Latin},
        {0xFF66, 0xFF9F, Kana}, {0x20000, 0x3134F, Han}};
    const auto* at = std::upper_bound(std::begin(ranges), std::end(ranges), c, [](uint32_t value, const Range& range) { return value < range.first; });
    return at != std::begin(ranges) && c <= (at - 1)->last ? (at - 1)->script : Other;
}

struct Known {
    const char* code;
    Script script;
    const char* own;    // letters that not every language of the script here writes
    const char* words;  // common words, and only ones that show the language or its near kin
};

// Written for this file from the grammar words of each language.
const std::vector<Known>& table() {
    static const std::vector<Known> all{
        {"zh", Han, "", ""}, {"ja", Kana, "", ""}, {"ko", Hangul, "", ""}, {"th", Thai, "", ""}, {"he", Hebrew, "", ""}, {"el", Greek, "", ""},
        {"hy", Armenian, "", ""}, {"ka", Georgian, "", ""}, {"bn", Bengali, "", ""}, {"pa", Gurmukhi, "", ""}, {"gu", Gujarati, "", ""}, {"ta", Tamil, "", ""}, {"te", Telugu, "", ""},
        {"ru", Cyrillic, "ыэёъщйь", "и в не на что с по это как для из от к но или был была были его ее её они мы вы только при уже если файл так все чтобы есть может нет до за об также после когда который которые не́ быть этот этого можно нельзя ошибка будет пока чем больше меньше этом эта эти том где тоже него между со же бы лишь под без сейчас"},
        {"uk", Cyrillic, "їєґіщйь", "і в не на що з до та для як від або але це за його її вони ми ви тільки при вже якщо файл так всі щоб є може немає після коли який які бути цей цього можна помилка буде під час також"},
        {"be", Cyrillic, "ўіыэёйь", "і ў не на што з да для як ад або але гэта за яго яе яны мы вы толькі пры ужо калі файл так усе каб ёсць можа няма пасля які якія быць памылка будзе таксама"},
        {"bg", Cyrillic, "ъщйь", "и в не на че с за от по да се е са като до но или този тази това които който която при вече ако файл само може няма има след когато беше ще бъде грешка трябва във със към"},
        {"sr", Cyrillic, "ђћјљњџ", "и у не на да се је за од са до као или али ово који која које при већ ако само може нема има после када био ће бити грешка мора није су"},
        {"mk", Cyrillic, "ѓќѕјљњџ", "и во не на да се е за од со до како или но ова кој која кои при веќе ако само може нема има после кога беше ќе биде грешка мора не́ се́ сите"},
        {"kk", Cyrillic, "әғқұһіңөүыйщэь", "және мен үшін бұл бар жоқ емес немесе бір деп файл болды керек"},
        {"mn", Cyrillic, "өүыэёйь", "ба нь байна энэ бол юм биш гэж байгаа файл болон өөр үед алдаа"},
        {"ar", Arabic, "ةىإأؤئ", "في من على إلى أن لا هذا هذه التي الذي ما مع عن كان قد أو ثم بعد كل لم هو هي بين غير تم يمكن ملف خطأ"},
        {"fa", Arabic, "گچپژی", "در از به که این را با است برای آن یک می شده نیست بر تا هم شد کرد یا اگر های نمی خطا پرونده کنید شود باید"},
        {"ur", Arabic, "ٹڈڑںےگچپژہھی", "کے کی میں ہے سے کا کو اور پر نہیں یہ ہیں نے کہ ایک کیا لیے"},
        {"hi", Devanagari, "", "के की में है से का को और पर नहीं यह हैं ने कि एक किया लिए या हो गया करें कर रहा त्रुटि फ़ाइल इस था"},
        {"mr", Devanagari, "ळ", "आहे आणि या ते व नाही आहेत हे ची चे च्या साठी करा झाले किंवा एक येथे असे होते त्रुटी आपण तर"},
        {"af", Latin, "êë", "die en van het vir wat met nie ook op om aan deur hierdie maar word dat hulle nog soos ons uit daar as by sal na gesê sy hy is"},
        {"az", Latin, "əğıçşöü", "və bu bir ilə üçün olan ki da də onun görə daha var deyil sonra həmin haqqında kimi olub bildirib azərbaycan"},
        {"bs", Latin, "ćčžšđ", "je se da su za na iz u koji kao nije biti od prema što će nakon tokom između također gdje vijesti općina sedmica sa"},
        {"ca", Latin, "àçèéíïòóúü", "el els les la de del que per amb una al es un ha com més dels també aquest aquesta seva però fins des entre"},
        {"cs", Latin, "ěščřžýáíéúůďťň", "a v se na je že pro jsou z který jeho ale s ve do to jak také už nebo při bude po této není podle jako od k"},
        {"cy", Latin, "ŵŷ", "yr yn y ar ac mae i o wedi ei am a gan bod roedd gyda fel fod bydd nid hyn eu ond sydd cymru hefyd neu rhwng"},
        {"da", Latin, "æøå", "og i det er at en for til af med som de den på har fra ikke der om kan bliver også efter ved sig var men eller"},
        {"eo", Latin, "ĉĝĥĵŝŭ", "la de en kaj estas por kiuj kiu ke kun al pri el ne ĝi oni sur ankaŭ kiel aŭ tiu sia sed estis pli per"},
        {"et", Latin, "äöõü", "ja on et ei ka kui selle oli ning üks mis saab veel oma või kes pärast seda üle kuid aastal jaoks tema siis"},
        {"eu", Latin, "", "eta da ez dira izan bat ere zuen dute duten baina bere du egin daude baino zen artean dela dago behar gaur hori hau"},
        {"fi", Latin, "äö", "ja on ei että se myös tai oli joka sen kun hän ovat mutta kuin mukaan vielä voi nyt jälkeen niin jo tämä sekä yksi"},
        {"ga", Latin, "áéíóú", "an na agus ar ag le go i sa a bhfuil ón is chun mar atá sé sí seo bhí faoi ach gur ní níos siad don idir"},
        {"hr", Latin, "ćčžšđ", "je se da su za na iz u koji kao nije biti od prema što će nakon tijekom između također gdje vijesti općina tjedan hrvatske izvješće"},
        {"hu", Latin, "áéíóöőúüű", "a az és hogy nem is egy meg mint de van aki volt már még szerint csak után ha vagy ezt több azt új két"},
        {"is", Latin, "ðþæáíóúýö", "og í að er á fyrir til sem um við með ekki var það frá hefur hann þær þetta eftir einnig en hafa því"},
        {"la", Latin, "āēīōū", "et in est non ad sed quod qui cum per de ut sunt ex atque eius etiam quae autem enim aut ab esse quam"},
        {"lg", Latin, "", "ne nga mu ku bwe nti ba okuva era waliwo oba naye nnyo okuba abantu kino ssaza mukutu ogwa"},
        {"lt", Latin, "ąčęėįšųūž", "ir į kad yra su iš tai už o ne kaip buvo dėl nuo jau po apie bei dar tačiau kuris šis bus"},
        {"lv", Latin, "āčēģīķļņšūž", "un ir ka ar par no uz kas kā arī vai to bija bet nav pēc lai jau vēl viņš pie līdz var šis tika"},
        {"mi", Latin, "āēīōū", "te ngā me i o ki he e mō ko ka kua kei tēnei ana mai atu nā tā rātou tētahi tērā ai a"},
        {"nb", Latin, "æøå", "og i det er at en for til av med som de den på har fra ikke om kan også etter blir ved seg var men eller sier nå"},
        {"nn", Latin, "æøå", "og i det er at ein for til av med som dei den på har frå ikkje om kan også etter blir ved seg var men eller seier no"},
        {"ro", Latin, "ăâîșțşţ", "de și în la cu o a din pe că este pentru un care se au mai al fost sau sunt după nu între acesta prin"},
        {"sk", Latin, "áäčďéíĺľňóôŕšťúýž", "a v sa na je že pre sú z ktorý jeho ale s vo do to ako aj už alebo pri bude po tejto nie podľa od k"},
        {"sl", Latin, "čšž", "in je da se na za so v ki z s tudi pa bo kot iz po bil še ali ni med od leta lahko"},
        {"sn", Latin, "", "uye kuti mu asi ivo vari kubva kana vanhu zviri ichi pamusoro nyika iyi zvakare zvino kusvika rimwe chete kwete nezve pamwe yavo"},
        {"so", Latin, "", "iyo ee in ka la oo ku ah ay waxaa waxa uu si aan ayaa ama dalka kadib sida ugu sheegay markii dadka waa"},
        {"sq", Latin, "ëç", "të dhe në e për është nga një me që ka së më si edhe janë do u nuk pas tyre ndaj gjatë"},
        {"st", Latin, "", "le ho ba ka ya eo hore tse ke ha se sa tsa ena di e jwalo empa kapa batho motse tsona hona bona lona naha"},
        {"sv", Latin, "åäö", "och i att det är en för av till som på med den de har från inte om kan också efter blir vid sig var men eller säger"},
        {"sw", Latin, "", "na ya kwa wa katika ni kuwa hiyo kama za au hii kutoka lakini pia yake baada watu zaidi alisema kila kwamba mwaka kuhusu"},
        {"tn", Latin, "", "le go ya mo ka ba ke gore ga e o se wa tsa mme kgotsa batho tsotlhe jaaka fela lefatshe kwa eno kgatlhanong puso"},
        {"ts", Latin, "", "na ku ka ya hi leswaku va eka ni swa ta vanhu lowu loko naswona swi ri kambe leswi kumbe vona laha tiko"},
        {"xh", Latin, "", "kwaye ukuba le nto abantu eli ngenxa kunye kodwa kwi yaye kukho emva kokuba ngexesha kwakunye ke yabo okanye lo"},
        {"yo", Latin, "ẹọṣ", "àti ní pé fún ti náà láti àwọn sí jẹ́ ó tàbí yìí kan kò nípa ohun wọ́n gẹ́gẹ́ bí nínú pẹ̀lú"},
        {"zu", Latin, "", "futhi ukuthi le nto abantu ngenxa kanye kodwa uma izwe kukhona ngemva ngesikhathi ngoba lokhu phakathi noma lapho kusho yabo"},
        {"en", Latin, "", "the of and to in is that for it with as was on are be this by from or an have not which at you they has were been their will can would could should when if there what who more about after into than its but all only one no we he she his her our your do does did how also other any these those over must cannot new please use used using being while during where without between same such because through first last many most some each may might said failed unable every under both own very just before until against so me my i"},
        {"fr", Latin, "œéèêàçùûîôâëï", "le la les des et est une du dans que pour pas sur qui au par avec ce il sont ne se plus ou aux cette être été ont mais comme sans fait elle nous vous leur ses son sa aussi peut tout tous entre après cet ces était deux même si où lors votre aucun impossible en de un à a d l n s qu vos chaque doit non veuillez quand selon encore toujours plusieurs avoir peuvent leurs vers depuis sous contre pendant quel quelle tous toutes toute autres autre notre nos je il elles moins très déjà"},
        {"de", Latin, "äöüß", "der die und das den von zu ist mit sich des auf für nicht ein eine als auch es an werden aus er hat dass sie nach wird bei einer um am sind noch wie einem über einen so zum war haben nur oder aber vor zur bis mehr durch man sein wurde kann diese dieser dieses wenn keine kein im in ihr wir ich muss können unter vom beim ihre ihren ihrer ihnen alle allen welche bereits ob beide zwei soll sollte keinen ohne gegen seit jedoch bitte konnte mehrere viele neue neuen neuer neues wo was war waren hatte sondern dabei damit anderen andere derzeit etwas uns mich dies"},
        {"es", Latin, "ñ¿¡áéíóú", "el la los las que y en un una por con no para es se del al lo como más pero sus le ha su o este sí porque esta entre cuando muy sin sobre también me hasta hay donde quien desde todo nos durante todos uno les ni contra otros ese eso había ante ellos e esto mí antes algunos ser fue son está puede si archivo de a debe tiene según cada nuevo nueva así mismo pueden están ya cual tras hacia otra otras esa esas nos usted ninguna ningún cuál tanto parte sólo solo era eran estos estas son hacer aunque mientras después"},
        {"pt", Latin, "ãõáéíóúçâêôà", "o a os as que e em um uma por com não para é se do da dos das no na nos nas ao aos mais mas foi como seu sua ou ser quando muito há já está eu também só pelo pela até isso ela entre depois sem mesmo seus quem são pode você de num numa às à estão"},
        {"it", Latin, "àèéìòù", "il lo la i gli le che e di un una per con non è si del della dei delle nel nella al alla da più ma sono come anche se questo questa stato ha o su dal dalla ci cui essere hanno tra perché dopo quando suo sua loro ed degli nei può viene già ancora solo molto l"},
        {"nl", Latin, "ëï", "de het een en van is dat op te zijn met voor niet aan er om ook als dan maar bij of uit nog naar heeft hij wordt door over ze zo hun meer geen worden was kan deze dit tot je kunnen al onder in u uw moet werd wel wat"},
        {"pl", Latin, "łśźżąęćńó", "i w nie na z do to że się jest o jak po co ale od za przez dla są tylko już lub być może był była tak te ten ta przy który która które oraz czy pod można nieprawidłowy plik jego jej ich"},
        {"tr", Latin, "ğışöüç", "ve bir bu için ile da de olarak daha çok gibi en olan sonra kadar ama ne veya değil var yok her o ise ancak olduğu tarafından mi içinde üzerinde bulunamadı hata dosya dosyası olmak geçersiz"},
        {"vi", Latin, "ơưđạảấầẩẫậắằẳẵặẹẻẽếềểễệỉịọỏốồổỗộớờởỡợụủứừửữựỳỵỷỹ", "và của là có không được trong cho một các với đã này người những khi từ để đến như tại về cũng theo sẽ vào ra bị nhưng hay hoặc nếu tin lỗi thể phải"},
        {"tl", Latin, "", "ang ng mga sa na ay at hindi para ito kung siya niya ko mo may ni kay nang din rin pa lang ba si sila nila kanilang kanyang isang ngunit dahil upang naman wala walang mula hanggang pero noong ating aking iyong namin natin tayo kami ka ikaw o maaaring kapag habang ayon pang nito"},
        {"id", Latin, "", "yang dan di ini itu dengan untuk tidak dari dalam pada adalah akan ke oleh juga ada atau sebagai karena bisa telah lebih anda sudah saat mereka kami kita dapat hanya jika bahwa namun seperti antara setelah ketika tersebut tak belum masih saya dia lagi hingga berkas galat kesalahan gagal bagi secara menjadi "
                            "opsi menemukan apabila menggunakan direktori ditemukan diberikan perintah mengatakan membuat memiliki kepada beberapa sejak seorang sekitar rupiah kantor uang selasa jumat minggu senin polisi pemerintah indonesia nomor jumlah ukuran pengguna tampilkan versi dokumen data layar jendela kata kunci objek tipe jenis perusahaan mobil rumah sakit coba bukan mungkin silakan alih tombol mengubah unduh unggah peramban sandi agar saja ingin bisa punya mau tentang apakah kota warga layanan perangkat akun jaringan hapus koneksi anggota wakil karyawan pria perempuan menurut daftar nilai pilih gunakan sedang semua baru satu dua tetapi harus perubahan sampai jika lain tahun hari orang negara kemudian baik besar serta maupun"},
        {"ms", Latin, "", "yang dan di ini itu dengan untuk tidak dari dalam pada adalah akan ke oleh juga ada atau sebagai kerana boleh telah lebih anda sudah semasa mereka kami kita dapat hanya jika bahawa namun seperti antara selepas ketika tersebut tak belum masih saya dia lagi sehingga fail ralat kesilapan gagal bagi secara menjadi "
                            "pilihan menemui sekiranya menggunakan direktori ditemui diberi arahan berkata membuat mempunyai kepada beberapa sejak seorang sekitar ringgit pejabat wang selasa jumaat ahad isnin polis kerajaan malaysia nombor jumlah saiz pengguna papar versi dokumen data skrin tetingkap kata kunci objek jenis syarikat kereta hospital cuba bukan mungkin sila tiada memerlukan bahasa ialah perlu cik encik awak beliau hendaklah manakala kementerian lelaki sahaja laluan tetapan pelayan paparan sijil perkhidmatan peranti arkib guna tetikus kekunci sambungan akaun rangkaian padam ubahsuai aksara ahli timbalan kakitangan wanita menurut senarai nilai pilih gunakan sedang semua baru satu dua tetapi mesti perubahan sampai jika lain tahun hari orang negara kemudian baik besar serta mahupun mahu ketua didapati memuat"}};
    return all;
}

using Mask = __uint128_t;  // one bit for each of up to 128 candidate languages

struct Vocabulary {
    std::unordered_map<std::string, Mask> words;  // a bit for each language of the table
    std::unordered_map<uint32_t, Mask> own;
};

const Vocabulary& vocabulary() {
    static const Vocabulary all = [] {
        Vocabulary v;
        if (table().size() > sizeof(Mask) * 8) throw std::logic_error("too many language candidates");
        Mask bit = 1;
        for (const auto& one : table()) {
            for (const auto& word : py_split(one.words)) v.words[word] |= bit;
            for (const auto letter : utf8_decode(one.own)) v.own[letter] |= bit;
            bit <<= 1;
        }
        return v;
    }();
    return all;
}

bool letter(uint32_t c) { return script_of(c) != Other || (c >= 0x300 && c <= 0x36F); }

}  // namespace

const std::vector<std::string>& known_languages() {
    static const std::vector<std::string> all = [] {
        std::vector<std::string> codes;
        for (const auto& one : table()) codes.emplace_back(one.code);
        return codes;
    }();
    return all;
}

std::string chinese_script(const std::string& text) {
    // Pairs that differ, the traditional form first: the common characters that exist in one script only.
    static const auto forms = [] {
        std::unordered_map<uint32_t, int> out;
        const auto pairs = utf8_decode(
            "們们國国這这會会說说對对時时發发來来經经與与灣湾為为個个後后開开關关學学長长現现機机點点東东業业實实從从動动軍军戰战黨党衛卫艦舰報报記记員员問问題题區区華华處处進进義义總总書书層层網网場场電电體体係系將将並并應应無无兩两見见計计當当議议產产頭头邊边條条隊队導导權权選选舉举號号"
            "錯错誤误檔档檢检視视設设定定變变數数據据輸输轉转換换連连線线請请認认證证訊讯號号過过還还讓让給给幾几單单雙双變变錄录專专門门間间聞闻聯联絡络則则別别執执飛飞馬马魚鱼鳥鸟車车輪轮運运達达違违遠远適适選选錢钱銀银鐵铁鋼钢鐘钟閉闭閱阅陽阳陰阴陸陆險险隨随難难離离雲云靈灵靜静韓韩頁页項项順顺須须預预頻频顯显風风飯饭館馆驗验驚惊"
            "夢梦歡欢歲岁歷历殺杀沒没漢汉決决況况滿满準准溫温災灾爾尔狀状獨独獲获環环療疗監监盤盘確确禮礼種种稱称穩稳窮穷競竞筆笔節节範范簡简糧粮約约級级紅红納纳純纯紙纸細细組组結结絕绝統统維维緊紧縣县縮缩續续織织羅罗聖圣職职聽听膽胆臨临興兴舊旧莊庄萬万葉叶藝艺藥药蘇苏蘭兰術术補补裝装規规覺觉觀观訂订討讨訓训許许訴诉評评詞词試试詳详語语課课調调談谈論论講讲謝谢識识譯译護护讀读貝贝負负財财責责貨货貴贵買买費费資资賓宾賣卖質质賽赛贊赞趙赵跡迹軟软較较載载輕轻輛辆辦办農农遲迟鄉乡鄧邓醫医釋释");
        for (size_t i = 0; i + 1 < pairs.size(); i += 2)
            if (pairs[i] != pairs[i + 1]) { out[pairs[i]] = 1; out[pairs[i + 1]] = -1; }
        return out;
    }();
    int traditional = 0, simplified = 0;
    for (const auto c : utf8_decode(text))
        if (const auto found = forms.find(c); found != forms.end()) ++(found->second > 0 ? traditional : simplified);
    return traditional == simplified ? "zh" : traditional > simplified ? "zh-Hant" : "zh-Hans";
}

bool languages_differ(const std::string& declared, const std::string& found) {
    static const std::map<std::string, std::string> same{{"iw", "he"}, {"in", "id"}, {"fil", "tl"}};
    const auto primary = [](const std::string& tag) {
        auto code = ascii_lower(split(replace_all(py_strip(tag), "_", "-"), '-').front());
        const auto newer = same.find(code);
        return newer == same.end() ? code : newer->second;
    };
    return !declared.empty() && !found.empty() && found != "und" && primary(declared) != primary(found);
}

LanguageGuess guess_language(const std::string& text, const LanguageRules& rules) {
    LanguageGuess guess;
    const auto sample = py_prefix(text, static_cast<size_t>(rules.max_chars));
    guess.sample_chars = py_len(sample);
    if (py_len(py_strip(sample)) < static_cast<size_t>(rules.min_chars)) return guess;
    const auto lower = utf8_decode(utf8_casefold(sample));
    // A word of an alphabet is about as much text as two characters of Han or one syllable block.
    std::array<double, Scripts> seen{};
    std::vector<std::string> words;
    std::string word;
    Script word_script = Other;
    const auto end_word = [&] {
        if (!word.empty()) { seen[word_script] += 1; words.push_back(std::move(word)); }
        word.clear();
        word_script = Other;
    };
    const auto& vocabulary_ = vocabulary();
    std::vector<std::pair<Mask, const Known*>> everyone;
    std::vector<const Known*> candidates;
    for (const auto& one : table()) {
        everyone.emplace_back(Mask{1} << everyone.size(), &one);
        if (std::find(rules.languages.begin(), rules.languages.end(), one.code) != rules.languages.end()) candidates.push_back(&one);
    }
    Mask own = 0;
    std::map<Mask, int> own_words;
    for (const auto c : lower) {
        const auto script = script_of(c);
        const bool unspaced = script == Han || script == Kana || script == Thai;
        if (unspaced) { end_word(); seen[script] += script == Thai ? 0.25 : 0.5; continue; }
        if (!letter(c) && c != 0x200C) {
            if (own) { ++own_words[own]; own = 0; }
            end_word();
            if (const auto mark = vocabulary_.own.find(c); mark != vocabulary_.own.end()) ++own_words[mark->second];
            continue;
        }
        if (word_script == Other) word_script = script;
        word += utf8_encode(c);
        if (const auto mark = vocabulary_.own.find(c); mark != vocabulary_.own.end()) own = own & mark->second ? own & mark->second : own ? own : mark->second;
    }
    if (own) ++own_words[own];
    end_word();
    // Names and terms in Latin letters are usual in other scripts, and say little about the language there.
    double others = 0;
    for (int one = 0; one < Other; ++one) if (one != Latin) others += seen[one];
    if (others * 2 >= seen[Latin]) seen[Latin] *= 0.1;
    const double japanese = seen[Kana] / std::max(1e-9, seen[Kana] + seen[Han]);
    double all = 0;
    for (int one = 0; one < Other; ++one) all += seen[one];
    if (all < 1) return guess;

    const auto has = [&](const char* code) { return std::any_of(candidates.begin(), candidates.end(), [&](const auto& one) { return std::string(code) == one->code; }); };
    std::array<double, Scripts> weight = seen;
    // Japanese is Han with kana among it; a stray の in Chinese is not enough.
    if (has("ja") && (japanese >= 0.08 || !has("zh"))) { weight[Kana] += weight[Han]; weight[Han] = 0; }
    else { weight[Han] += weight[Kana]; weight[Kana] = 0; }
    std::map<Mask, int> word_hits;
    for (const auto& one : words)
        if (const auto found = vocabulary_.words.find(one); found != vocabulary_.words.end()) ++word_hits[found->second];
    std::vector<std::pair<double, const Known*>> ranked;
    for (int one = 0; one < Other; ++one) {
        if (weight[one] == 0) continue;
        const auto writes = [&](const auto& entry) { return entry.second->script == one; };
        if (std::count_if(everyone.begin(), everyone.end(), writes) == 1) {
            const auto* only = std::find_if(everyone.begin(), everyone.end(), writes)->second;
            if (std::find(candidates.begin(), candidates.end(), only) != candidates.end()) ranked.emplace_back(weight[one], only);
            continue;
        }
        std::vector<std::pair<double, const Known*>> standing;
        double sum = 0.5;  // a language not known here
        for (const auto& [bit, language] : everyone) {
            if (language->script != one) continue;
            // Each common word speaks for the languages that have it. The languages not asked for take part, so
            // that Italian among Spanish and French candidates stays undecided.
            const bool asked = std::find(candidates.begin(), candidates.end(), language) != candidates.end();
            double hits = asked ? 1 : 0;
            bool any = false;
            for (const auto& [mask, count] : word_hits) if (mask & bit) { hits += count; any = true; }
            for (const auto& [mask, count] : own_words) if (mask & bit) { hits += 1.5 * count; any = true; }
            // Unrequested languages with no matching feature contribute no evidence.
            // Counting each as a competitor made confidence depend on table size.
            if (!asked && !any) continue;
            if (!any) hits -= 0.7;
            standing.emplace_back(hits, asked ? language : nullptr);
        }
        double best = 0;
        for (const auto& [hits, _] : standing) best = std::max(best, hits);
        for (auto& [hits, _] : standing) sum += hits = std::exp(1.6 * (hits - std::max(0.0, best - 4)));
        for (const auto& [odds, language] : standing) if (language) ranked.emplace_back(weight[one] * odds / sum, language);
    }
    if (ranked.empty()) return guess;
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    guess.confidence = std::min(1.0, ranked.front().first / all);
    guess.margin = std::min(1.0, (ranked.front().first - (ranked.size() > 1 ? ranked[1].first : 0)) / all);
    if (guess.confidence < rules.min_confidence || guess.margin < rules.min_margin) return guess;
    const auto& best = *ranked.front().second;
    guess.language = best.code;
    guess.settled_by = best.script == Latin || best.script == Cyrillic || best.script == Arabic || best.script == Devanagari ? "words" : "script";
    if (guess.language == "zh") guess.language = chinese_script(sample);
    return guess;
}

}  // namespace ghn
