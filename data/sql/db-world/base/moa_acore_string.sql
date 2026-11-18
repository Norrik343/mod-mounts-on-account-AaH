SET @ENTRY:=45000;

-- English text stays in acore_string
DELETE FROM `acore_string` WHERE `entry`=@ENTRY+0;
INSERT INTO `acore_string` (`entry`, `content_default`) VALUES
(@ENTRY+0, 'This server is running the |cff4CFF00mounts on account|r module.');

-- Translations now live in acore_string_locale, one row per language
DELETE FROM `acore_string_locale` WHERE `entry`=@ENTRY+0;
INSERT INTO `acore_string_locale` (`entry`, `locale`, `content`) VALUES
(@ENTRY+0, 'esES', 'Este servidor está ejecutando el módulo |cff4CFF00mounts on account|r.'),
(@ENTRY+0, 'esMX', 'Este servidor está ejecutando el módulo |cff4CFF00mounts on account|r.');
