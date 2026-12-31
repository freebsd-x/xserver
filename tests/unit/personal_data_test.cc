// Notes, events and contacts as text, when a repeating event happens, and calendar and
// address files read and written. All made up.
#include "shared/personal_data.h"
#include "xserver/personal_formats.h"

#include <cstdlib>
#include <ctime>
#include <gtest/gtest.h>

using namespace fbx::shared::personal;
using namespace fbx::xserver::formats;

namespace {

int D(int y, int m, int d) { return dayOf(y, m, d); }

std::string days(const Event& e, int from, int to) {
    std::string s;
    for (const int d : occurrences(e, from, to)) s += (s.empty() ? "" : " ") + dayText(d).substr(5);
    return s;
}

Event event(int day, Repeat r, int every = 1) {
    Event e;
    e.day = day;
    e.repeat = r;
    e.every = every;
    return e;
}

std::string ics(const std::string& inside) {
    return "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nSUMMARY:X\r\n" + inside + "END:VEVENT\r\nEND:VCALENDAR\r\n";
}
Event one(const std::string& inside, uint32_t simplified = 0) {
    const Ics r = readIcs(ics(inside));
    EXPECT_EQ(r.events.size(), 1u);
    EXPECT_EQ(r.simplified, simplified) << inside;
    return r.events.empty() ? Event{} : r.events[0];
}

struct Zone {
    explicit Zone(const char* z) { ::setenv("TZ", z, 1); ::tzset(); }
    ~Zone() { ::unsetenv("TZ"); ::tzset(); }
};

}  // namespace

TEST(PersonalData, TextThereAndBack) {
    Note n;
    n.id = 7;
    n.title = "a=b | c";
    n.body = "+\n# not a comment\n\\n and \\ and\r\n=\n한글 🎂\n";
    n.pinned = true;
    n.other = {{"later", "kept"}};
    const auto back = readRecords("# a file\n\n" + writeAll<Note>({n, n}));
    ASSERT_EQ(back.size(), 2u);
    const Note m = noteFrom(back[1]);
    EXPECT_EQ(m.body, n.body);
    EXPECT_EQ(m.title, n.title);
    EXPECT_EQ(fieldsOf(m), fieldsOf(n));
    EXPECT_TRUE(readRecords("nothing\nid=3\n").empty());
    EXPECT_EQ(noteFrom(readRecords("+\nid=-1\ncolor=99\npinned")[0]).id, 0u);
}

TEST(PersonalData, CutsAtACharacter) {
    EXPECT_EQ(cut("한글", 5), "한");
    EXPECT_EQ(cut("한글", 6), "한글");
    char small[6];
    put(small, "한글");
    EXPECT_STREQ(small, "한");
}

// What a save window is told to start with has 127 bytes: the ending stays, no letter is halved.
TEST(PersonalData, LongNamesToSaveKeepTheirEnding) {
    std::string ko;
    for (int i = 0; i < 60; ++i) ko += "한";
    EXPECT_EQ(cutName("notes.txt", 127), "notes.txt");
    const std::string pdf = cutName(ko + ".pdf", 127);
    EXPECT_EQ(pdf, ko.substr(0, 123) + ".pdf");
    EXPECT_EQ(cutName(ko, 127), ko.substr(0, 126));
    EXPECT_EQ(cutName(ko + ". " + ko, 127), ko.substr(0, 126));      // (no ending, only a full stop)
    EXPECT_EQ(cutSaveStart("/home/me//" + ko + ".pdf", 127), "/home/me//" + ko.substr(0, 111) + ".pdf");
    EXPECT_EQ(cutSaveStart("/" + ko + "//a.pdf", 127), "a.pdf");         // no room for the folder: not half of it
    EXPECT_EQ(cutSaveStart("/" + ko, 127), "");
    EXPECT_EQ(cutSaveStart("/home/me", 127), "/home/me");
}

TEST(PersonalData, Days) {
    EXPECT_EQ(dayOf(1970, 1, 1), 0);
    EXPECT_EQ(dayText(dayOf(2000, 2, 29)), "2000-02-29");
    EXPECT_EQ(weekdayOf(D(2026, 12, 16)), 3);
    EXPECT_EQ(weekdayOf(D(1969, 12, 28)), 0);
    for (int d = -800000; d < 800000; d += 997) { const Date x = dateOf(d); EXPECT_EQ(dayOf(x.year, x.month, x.day), d); }
    EXPECT_EQ(dayFrom("2026-02-29"), kNoDay);
    EXPECT_EQ(dayFrom("2026-2-9"), kNoDay);
}

TEST(PersonalData, Repeats) {
    EXPECT_EQ(days(event(D(2026, 12, 30), Repeat::Never), D(2026, 12, 1), D(2027, 1, 31)), "12-30");
    EXPECT_EQ(days(event(D(2026, 12, 30), Repeat::Daily, 3), D(2027, 1, 1), D(2027, 1, 9)), "01-02 01-05 01-08");
    EXPECT_EQ(days(event(D(2026, 12, 30), Repeat::Daily), D(2026, 12, 1), D(2027, 1, 1)), "12-30 12-31 01-01");
    EXPECT_EQ(days(event(D(2026, 12, 16), Repeat::Weekly), D(2026, 12, 1), D(2027, 1, 5)), "12-16 12-23 12-30");
    Event w = event(D(2026, 12, 16), Repeat::Weekly, 2);       // a Wednesday
    w.weekdays = 1 << 1 | 1 << 3 | 1 << 0;                    // Mon, Wed, Sun
    EXPECT_EQ(days(w, D(2026, 12, 1), D(2027, 1, 13)), "12-16 12-20 12-28 12-30 01-03 01-11 01-13");
    // Far from its start it's the same as counted from there.
    for (int from = D(2030, 1, 1); from < D(2030, 3, 1); ++from) {
        std::vector<int> some;
        for (const int d : occurrences(w, w.day, D(2030, 6, 1))) if (d >= from) some.push_back(d);
        ASSERT_EQ(occurrences(w, from, D(2030, 6, 1)), some);
    }
    EXPECT_EQ(days(event(D(2026, 1, 31), Repeat::Monthly), D(2026, 1, 1), D(2026, 6, 30)), "01-31 03-31 05-31");
    EXPECT_EQ(days(event(D(2026, 11, 15), Repeat::Monthly, 2), D(2026, 12, 1), D(2027, 4, 1)), "01-15 03-15");
    Event t = event(D(2026, 12, 8), Repeat::Monthly);          // the second Tuesday
    t.nth = 2;
    EXPECT_EQ(days(t, D(2026, 12, 1), D(2027, 3, 31)), "12-08 01-12 02-09 03-09");
    t = event(D(2026, 12, 25), Repeat::Monthly);               // the last Friday
    t.nth = -1;
    EXPECT_EQ(days(t, D(2026, 12, 1), D(2027, 3, 31)), "12-25 01-29 02-26 03-26");
    Event leap = event(D(2024, 2, 29), Repeat::Yearly);
    EXPECT_EQ(days(leap, D(2025, 1, 1), D(2028, 12, 31)), "02-29");
    leap.birthday = true;
    EXPECT_EQ(days(leap, D(2025, 1, 1), D(2028, 12, 31)), "02-28 02-28 02-28 02-29");
}

TEST(PersonalData, RepeatsEndSkipAndMove) {
    Event e = event(D(2026, 12, 1), Repeat::Daily);
    e.until = D(2026, 12, 4);
    e.skipped = {D(2026, 12, 2)};
    EXPECT_EQ(days(e, D(2026, 11, 1), D(2027, 1, 1)), "12-01 12-03 12-04");
    EXPECT_EQ(occurrences(e, D(2026, 12, 1), D(2026, 12, 4), true).size(), 4u);
    EXPECT_EQ(dayOfCount(e, 10), D(2026, 12, 10));
    EXPECT_EQ(dayOfCount(event(D(2024, 2, 29), Repeat::Yearly), 3), D(2032, 2, 29));
    Event w = event(D(2026, 12, 18), Repeat::Weekly);          // Fri; on Fri and Sat
    w.weekdays = 1 << 5 | 1 << 6;
    w.skipped = {D(2026, 12, 19)};
    moveSeries(w, 1);
    EXPECT_EQ(days(w, D(2026, 12, 1), D(2026, 12, 31)), "12-19 12-26 12-27");
    EXPECT_EQ(repeatText(w), "Every week on Sat and Sun");
    w.every = 2;
    w.until = D(2027, 1, 31);
    EXPECT_EQ(repeatText(w), "Every 2 weeks on Sat and Sun, until 2027-01-31");
    const Event back = eventFrom(fieldsOf(w));
    EXPECT_EQ(fieldsOf(back), fieldsOf(w));
    EXPECT_EQ(back.skipped, w.skipped);
}

TEST(PersonalData, EveryOtherWeekHasTheWeeksItWasWrittenWith) {
    const auto ruled = [](const std::string& rule, const char* start = "DTSTART:20261206T090000\r\n") {      // a Sunday
        const auto all = readIcs("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nSUMMARY:X\r\n" + std::string(start) +
                                 "RRULE:" + rule + "\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n").events;
        return all.empty() ? Event{} : all[0];
    };
    const int from = D(2026, 12, 1), to = D(2027, 1, 10);
    const Event us = ruled("FREQ=WEEKLY;INTERVAL=2;WKST=SU;BYDAY=SU,WE");
    EXPECT_EQ(days(us, from, to), "12-06 12-09 12-20 12-23 01-03 01-06");
    EXPECT_EQ(days(ruled("FREQ=WEEKLY;INTERVAL=2;BYDAY=SU,WE"), from, to), "12-06 12-16 12-20 12-30 01-03");
    // Kept, and written out again as it came.
    EXPECT_EQ(days(eventFrom(fieldsOf(us)), from, to), days(us, from, to));
    const std::string out = writeIcs({us});
    EXPECT_NE(out.find("WKST=SU"), std::string::npos);
    EXPECT_EQ(days(readIcs(out).events.at(0), from, to), days(us, from, to));
    EXPECT_EQ(ruled("FREQ=WEEKLY;WKST=SU;BYDAY=SU,WE").week_from, 1);          // (every week: it's nothing)
    // The whole of it moved by a day: its days stay as far apart.
    Event e = event(D(2026, 12, 5), Repeat::Weekly);                         // Sat; on Sat and Sun
    e.weekdays = 1 << 6 | 1;
    e.every = 2;
    EXPECT_EQ(days(e, from, to), "12-05 12-06 12-19 12-20 01-02 01-03");
    moveSeries(e, 1);
    EXPECT_EQ(days(e, from, to), "12-06 12-07 12-20 12-21 01-03 01-04");
    // The last Friday, moved to a Wednesday that isn't the last.
    Event last = event(D(2026, 12, 25), Repeat::Monthly);
    last.nth = -1;
    moveSeries(last, -2);
    EXPECT_EQ(days(last, from, to), "12-23");
}

TEST(PersonalData, Birthdays) {
    Contact c;
    EXPECT_TRUE(setBirthday(c, "1985-03-02"));
    EXPECT_EQ(birthdayText(c), "1985-03-02");
    EXPECT_TRUE(setBirthday(c, "--0302"));
    EXPECT_EQ(birthdayText(c), "--03-02");
    EXPECT_TRUE(setBirthday(c, "02-29"));
    EXPECT_FALSE(setBirthday(c, "1985-02-29"));
    EXPECT_FALSE(setBirthday(c, "March 2"));
    EXPECT_EQ(birthdayText(c), "--02-29");
    EXPECT_TRUE(setBirthday(c, ""));
    EXPECT_EQ(birthdayText(c), "");
}

TEST(Ics, WhatWeWriteWeRead) {
    Event a = event(D(2026, 12, 16), Repeat::Weekly, 2);
    a.uid = "abc";
    a.title = "Band, practice; \\o/";
    a.place = "Café 한글 ";
    for (int i = 0; i < 12; ++i) a.place += "어딘가 ";
    a.place = cut(a.place, a.place.size() - 1);
    a.notes = "line one\nline two";
    a.weekdays = 1 << 3 | 1 << 5;
    a.start = 19 * 60 + 30;
    a.end = 30;                                                // past midnight
    a.until = D(2027, 3, 1);
    a.skipped = {D(2026, 12, 18)};
    a.reminder = 90;
    Event b = event(D(2026, 12, 25), Repeat::Yearly);
    b.uid = "b";
    b.title = "Holiday";
    b.all_day = true;
    b.start = b.end = 0;
    Event c = event(D(2026, 12, 25), Repeat::Monthly);
    c.uid = "c";
    c.title = "Last Friday";
    c.nth = -1;
    const std::string text = writeIcs({a, b, c});
    for (size_t at = 0, nl; (nl = text.find("\r\n", at)) != std::string::npos; at = nl + 2) ASSERT_LE(nl - at, 75u);
    const Ics back = readIcs(text);
    ASSERT_EQ(back.events.size(), 3u);
    EXPECT_EQ(back.simplified, 0u);
    EXPECT_EQ(fieldsOf(back.events[0]), fieldsOf(a));
    EXPECT_EQ(fieldsOf(back.events[1]), fieldsOf(b));
    EXPECT_EQ(fieldsOf(back.events[2]), fieldsOf(c));
}

TEST(Ics, OtherPeoplesFiles) {
    const Zone seoul("Asia/Seoul");
    Event e = one("DTSTART:20261216T003000Z\nDTEND:20261216T013000Z\nBEGIN:VALARM\nDESCRIPTION:no\nTRIGGER;RELATED=START:-P1DT2H\nEND:VALARM\n");
    EXPECT_EQ(e.day, D(2026, 12, 16));
    EXPECT_EQ(e.start, 9 * 60 + 30);
    EXPECT_EQ(e.end, 10 * 60 + 30);
    EXPECT_EQ(e.reminder, 26 * 60);
    EXPECT_EQ(e.notes, "");
    // 8 in the evening in New York: the next morning here, so the days of the week are the next ones.
    e = one("DTSTART;TZID=\"America/New_York\":20261214T200000\nDURATION:PT45M\nRRULE:FREQ=WEEKLY;BYDAY=MO,SA;COUNT=3\n");
    EXPECT_EQ(e.start, 10 * 60);
    EXPECT_EQ(e.end, 10 * 60 + 45);
    EXPECT_EQ(days(e, D(2026, 12, 1), D(2027, 2, 1)), "12-15 12-20 12-22");
    e = one("DTSTART;TZID=America/New_York:20261214T200000\nRRULE:FREQ=MONTHLY;COUNT=3\n");
    EXPECT_EQ(days(e, D(2026, 12, 1), D(2027, 12, 1)), "12-15 01-15 02-15");
    e = one("DTSTART;TZID=America/New_York:20261231T200000\nRRULE:FREQ=YEARLY;COUNT=2\n");
    EXPECT_EQ(days(e, D(2026, 12, 1), D(2029, 1, 31)), "01-01 01-01");
    e = one("DTSTART;TZID=America/New_York:20270131T200000\nRRULE:FREQ=YEARLY;COUNT=2\n");
    EXPECT_EQ(days(e, D(2027, 1, 1), D(2029, 1, 31)), "02-01 02-01");
    // (The 31st there isn't the 1st of every month here; nor is each 28th the 29th.)
    e = one("DTSTART;TZID=America/New_York:20261231T200000\nRRULE:FREQ=MONTHLY\n", 1);
    EXPECT_EQ(e.repeat, Repeat::Never);
    EXPECT_EQ(e.day, D(2027, 1, 1));
    EXPECT_EQ(one("DTSTART;TZID=America/New_York:20261228T200000\nRRULE:FREQ=MONTHLY\n", 1).repeat, Repeat::Never);
    EXPECT_EQ(one("DTSTART;TZID=America/New_York:20270228T200000\nRRULE:FREQ=YEARLY\n", 1).repeat, Repeat::Never);
    e = one("DTSTART;TZID=America/New_York:20260714T200000\n");    // (summer time)
    EXPECT_EQ(e.start, 9 * 60);
    e = one("DTSTART;TZID=Nowhere/Else:20260714T200000\n");
    EXPECT_EQ(e.start, 20 * 60);
    e = one("DTSTART;VALUE=DATE:20261224\nDTEND;VALUE=DATE:20261225\nRRULE:FREQ=MONTHLY;BYDAY=TH;BYSETPOS=4;UNTIL=20270301\n");
    EXPECT_TRUE(e.all_day);
    EXPECT_EQ(days(e, D(2026, 12, 1), D(2027, 12, 1)), "12-24 01-28 02-25");
    e = one("DTSTART:20261214T090000\nRRULE:FREQ=DAILY;BYDAY=MO,TU,WE,TH,FR;UNTIL=20261218T000000Z\n");
    EXPECT_EQ(days(e, D(2026, 12, 1), D(2027, 1, 1)), "12-14 12-15 12-16 12-17 12-18");
    // What can't be said is one event, and is counted.
    e = one("DTSTART:20261214T090000\nRRULE:FREQ=YEARLY;BYMONTH=1,6\n", 1);
    EXPECT_EQ(e.repeat, Repeat::Never);
    e = one("DTSTART;VALUE=DATE:20261224\nDTEND;VALUE=DATE:20261231\n", 1);
    EXPECT_EQ(e.day, D(2026, 12, 24));
    EXPECT_TRUE(readIcs("not a calendar").events.empty());
    EXPECT_TRUE(readIcs(ics("DTSTART:2026\n")).events.empty());
    EXPECT_TRUE(readIcs(ics("DTSTART:20261214T090000\nSTATUS:CANCELLED\n")).events.empty());
}

// Outlook's names for the zones aren't ours: the file says what they are.
TEST(Ics, AZoneTheFileDescribes) {
    const Zone seoul("Asia/Seoul");
    const std::string zone = "BEGIN:VCALENDAR\r\nBEGIN:VTIMEZONE\r\nTZID:Eastern Standard Time\r\n"
        "BEGIN:STANDARD\r\nDTSTART:16010101T020000\r\nTZOFFSETFROM:-0400\r\nTZOFFSETTO:-0500\r\nRRULE:FREQ=YEARLY;INTERVAL=1;BYDAY=1SU;BYMONTH=11\r\nEND:STANDARD\r\n"
        "BEGIN:DAYLIGHT\r\nDTSTART:16010101T020000\r\nTZOFFSETFROM:-0500\r\nTZOFFSETTO:-0400\r\nRRULE:FREQ=YEARLY;INTERVAL=1;BYDAY=2SU;BYMONTH=3\r\nEND:DAYLIGHT\r\nEND:VTIMEZONE\r\n";
    const auto start = [&](const char* at, const char* name = "Eastern Standard Time") {
        const Ics r = readIcs(zone + "BEGIN:VEVENT\r\nUID:o\r\nSUMMARY:Meeting\r\nDTSTART;TZID=\"" + name + "\":" + at + "\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n");
        return r.events.size() == 1 ? dayText(r.events[0].day) + " " + std::to_string(r.events[0].start / 60) : std::string("none");
    };
    EXPECT_EQ(start("20261214T200000"), "2026-12-15 10");
    EXPECT_EQ(start("20270115T200000"), "2027-01-16 10");    // (the change was the year before)
    EXPECT_EQ(start("20260714T200000"), "2026-07-15 9");
    EXPECT_EQ(start("20270313T200000"), "2027-03-14 10");    // the day before summer time, and the day itself
    EXPECT_EQ(start("20270314T200000"), "2027-03-15 9");
    EXPECT_EQ(start("20271106T200000"), "2027-11-07 9");
    EXPECT_EQ(start("20271107T200000"), "2027-11-08 10");
    EXPECT_EQ(start("20261214T200000", "Nobody's Time"), "2026-12-14 20");
}

TEST(Ics, OneTimeOfASeriesMoved) {
    const Ics r = readIcs("BEGIN:VEVENT\nUID:s\nSUMMARY:Class\nDTSTART:20261201T090000\nRRULE:FREQ=WEEKLY\nEXDATE:20261208T090000\nEND:VEVENT\n"
                          "BEGIN:VEVENT\nUID:s\nSUMMARY:Class, later\nRECURRENCE-ID:20261215T090000\nDTSTART:20261215T140000\nEND:VEVENT\n"
                          "BEGIN:VEVENT\nUID:s\nRECURRENCE-ID:20261222T090000\nDTSTART:20261222T090000\nSTATUS:CANCELLED\nEND:VEVENT\n");
    ASSERT_EQ(r.events.size(), 2u);
    EXPECT_EQ(days(r.events[0], D(2026, 12, 1), D(2026, 12, 31)), "12-01 12-29");
    EXPECT_EQ(r.events[1].start, 14 * 60);
    EXPECT_NE(r.events[0].uid, r.events[1].uid);
}

TEST(Vcf, WhatWeWriteWeRead) {
    Contact c;
    c.uid = "u1";
    c.first = "Mina";
    c.last = "Kim; Lee";
    c.organization = "Example, Inc.";
    c.phones = {{"Mobile", "+82 10-0000-0000"}, {"Work", "02 000 0000"}, {"Phone", "123"}};
    c.emails = {{"Home", "mina@example.org"}, {"Email", "m@example.com"}};
    c.address = "1 Example Street\nSeoul 00000\nKorea";
    c.notes = "Likes tea\nand 🎂";
    setBirthday(c, "--02-29");
    Contact d;
    d.uid = "u2";
    d.organization = "Only a company";
    const auto back = readVcf(writeVcf({c, d}));
    ASSERT_EQ(back.size(), 2u);
    EXPECT_EQ(fieldsOf(back[0]), fieldsOf(c));
    EXPECT_EQ(fieldsOf(back[1]), fieldsOf(d));
}

TEST(Vcf, CardsInTheOlderKoreanEncoding) {
    const auto r = readVcf(
        "BEGIN:VCARD\r\nVERSION:2.1\r\nN;CHARSET=EUC-KR;ENCODING=QUOTED-PRINTABLE:=B1=E8;=B9=CE=BC=F6\r\nTEL;CELL:010\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\r\nVERSION:2.1\r\nN:\xB1\xE8;\xB9\xCE\xBC\xF6\r\nORG:\xC8\xB8\xBB\xE7\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\r\nN:Kim;Caf\xC3\xA9\r\nEND:VCARD\r\n"                       // (as it is now)
        "BEGIN:VCARD\r\nN;CHARSET=UTF-8:Kim;A\xB1\xE8\r\nEND:VCARD\r\n");             // (it says it's something else)
    ASSERT_EQ(r.size(), 4u);
    EXPECT_EQ(r[0].last + " " + r[0].first, "김 민수");
    EXPECT_EQ(r[1].last + " " + r[1].first, "김 민수");
    EXPECT_EQ(r[1].organization, "회사");
    EXPECT_EQ(r[2].first, "Café");
    EXPECT_EQ(r[3].first, "A\xB1\xE8");
}

// One without a name is shown by its number or address, which isn't its name afterwards.
TEST(Vcf, OneWithoutANameHasNone) {
    Contact phone, mail;
    phone.phones = {{"Mobile", "02 123 4567"}};
    mail.emails = {{"Email", "ann@x.org"}};
    const auto r = readVcf(writeVcf({phone, mail}));
    ASSERT_EQ(r.size(), 2u);
    for (const Contact& c : r) EXPECT_EQ(c.first + c.last, "");
    EXPECT_EQ(r[0].name(), "02 123 4567");
    EXPECT_EQ(r[1].name(), "ann@x.org");
}

TEST(Vcf, OtherPeoplesCards) {
    const auto r = readVcf(
        "BEGIN:VCARD\r\nVERSION:2.1\r\nN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:=EA=B9=80;=EB=AF=\r\n=BC;;;\r\nTEL;CELL;PREF:010\r\nTEL;WORK;FAX:02\r\nEND:VCARD\r\n"
        "BEGIN:VCARD\nVERSION:4.0\nFN:Ann Other Person\nTEL;VALUE=uri;TYPE=\"voice,home\":tel:+1-555\nitem1.EMAIL;type=INTERNET;type=WORK:a@example.org\n"
        "ADR;TYPE=HOME:;;2 Road;Town;;Z1;Land\nBDAY:19850302T000000Z\nPHOTO;ENCODING=b:AAAA\n BBBB\nEND:VCARD\n"
        "BEGIN:VCARD\nN:X;Y\nBDAY;X-APPLE-OMIT-YEAR=1604:1604-03-02\nEND:VCARD\n"
        "BEGIN:VCARD\nVERSION:3.0\nEND:VCARD\nBEGIN:VCARD\nFN:cut short");
    ASSERT_EQ(r.size(), 3u);
    EXPECT_EQ(r[0].last + r[0].first, "김민");
    EXPECT_EQ(r[0].phones, (std::vector<Contact::Labelled>{{"Mobile", "010"}, {"Fax", "02"}}));
    EXPECT_EQ(r[1].first, "Ann");
    EXPECT_EQ(r[1].last, "Other Person");
    EXPECT_EQ(r[1].phones, (std::vector<Contact::Labelled>{{"Home", "+1-555"}}));
    EXPECT_EQ(r[1].emails, (std::vector<Contact::Labelled>{{"Work", "a@example.org"}}));
    EXPECT_EQ(r[1].address, "2 Road\nTown Z1\nLand");
    EXPECT_EQ(birthdayText(r[1]), "1985-03-02");
    EXPECT_EQ(birthdayText(r[2]), "--03-02");
}

TEST(Contacts, NamesAsTheyreSaid) {
    EXPECT_EQ(fullName("Ann", "Lee"), "Ann Lee");
    EXPECT_EQ(fullName("길동", "홍"), "홍길동");
    EXPECT_EQ(fullName("太郎", "山田"), "山田太郎");
    EXPECT_EQ(fullName("Mina", "김"), "Mina 김");
    EXPECT_EQ(fullName("길동 ", "홍"), "길동  홍");         // (not only a name's letters: left as written)
    EXPECT_EQ(fullName("", "홍"), "홍");
    EXPECT_EQ(fullName("길동", ""), "길동");
    EXPECT_EQ(fullName("\xEA\xB8", "홍"), "\xEA\xB8 홍");
}

// Whatever is in the file, it's read to its end without harm.
TEST(Formats, Nonsense) {
    const std::string good = writeIcs({event(D(2026, 12, 16), Repeat::Weekly)}) + "RRULE:FREQ=MONTHLY;BYDAY=2TU\nDTSTART;TZID=Asia/Seoul:20261216T000000\n"
                             "BEGIN:VCARD\nN;ENCODING=QUOTED-PRINTABLE:=EA=\nTEL;TYPE=\"x:1\nBDAY:1\nEND:VCARD\n";
    std::srand(1);
    for (int i = 0; i < 20000; ++i) {
        std::string s = good;
        for (int k = std::rand() % 8; k >= 0; --k) {
            const size_t at = static_cast<size_t>(std::rand()) % s.size();
            if (std::rand() % 3 == 0) s.erase(at, static_cast<size_t>(std::rand() % 20));
            else s[at] = ";:=\\,\n\"0T-PZ\xEA"[std::rand() % 13];
            if (s.empty()) break;
        }
        (void)readIcs(s);
        (void)readVcf(s);
    }
}
